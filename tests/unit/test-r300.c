/*
 * ATI R300 3D pipeline tests
 *
 * The interpreters are checked against known results. The renderers for host
 * GPUs, and with them the shader translators, are then checked against the
 * interpreters: random programs, textures and pixel operations have to give
 * the same picture on the host GPU as in the reference renderer.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <math.h>
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "qemu/memalign.h"
#include "qemu/units.h"
#include "../../hw/display/r300/r300.h"
#include "../../hw/display/r300/r300_pvs.h"
#include "../../hw/display/r300/r300_us.h"

#define VRAM_SIZE   (4 * MiB)
#define COLOR       0
#define DEPTH       (512 * KiB)
#define TEXTURES    (1 * MiB)
#define W           64
#define H           64

/* ---- a machine that is all video memory, but for what is behind bus ---- */

typedef struct Machine {
    R300State st;
    uint8_t *vram;
    const R300RendererOps *ops;
    R300Renderer *r;
    uint64_t version;               /* of the texels */
    uint32_t bus;                   /* 0: no memory on the bus */
} Machine;

static bool env_read(void *opaque, uint32_t addr, void *dst, uint32_t len)
{
    Machine *m = opaque;

    if (addr >= VRAM_SIZE || len > VRAM_SIZE - addr) {
        return false;
    }
    memcpy(dst, m->vram + addr, len);
    return true;
}

static bool env_to_vram(void *opaque, uint32_t addr, uint32_t *off,
                        uint32_t *avail)
{
    Machine *m = opaque;
    uint32_t end = m->bus ? m->bus : VRAM_SIZE;

    *off = addr;
    *avail = end - addr;
    return addr < end;
}

static bool machine_init(Machine *m, const R300RendererOps *ops)
{
    m->ops = ops;
    m->vram = qemu_memalign(64 * KiB, VRAM_SIZE);
    memset(m->vram, 0, VRAM_SIZE);
    m->r = ops->create(m->vram, VRAM_SIZE, NULL);
    return m->r;
}

static void machine_exit(Machine *m)
{
    if (m->r) {
        m->ops->destroy(m->r);
    }
    qemu_vfree(m->vram);
}

static void reg(Machine *m, uint32_t addr, uint32_t val)
{
    r300_state_write(&m->st, addr, val);
}

static void regf(Machine *m, uint32_t addr, float f)
{
    uint32_t v;

    memcpy(&v, &f, 4);
    reg(m, addr, v);
}

/* ---- programs ---- */

#define SWZ(x, y, z, w)     ((x) << 13 | (y) << 16 | (z) << 19 | (w) << 22)
#define SWZ_XYZW            SWZ(0, 1, 2, 3)
#define SWZ_0000            SWZ(4, 4, 4, 4)

static uint32_t vs_dst(unsigned op, unsigned type, unsigned reg, unsigned mask)
{
    return op | type << 8 | reg << 13 | mask << 20;
}

static uint32_t vs_src(unsigned type, unsigned reg, uint32_t swz)
{
    return type | reg << 5 | swz;
}

/* outputs 0 to 2 = inputs 0 to 2 */
static void set_vertex_program(Machine *m)
{
    reg(m, R_VAP_PVS_UPLOAD_ADDRESS, R300_PVS_CODE);
    for (int i = 0; i < 3; i++) {
        reg(m, R_VAP_PVS_UPLOAD_DATA, vs_dst(VE_ADD, PVS_DST_OUT, i, 0xf));
        reg(m, R_VAP_PVS_UPLOAD_DATA, vs_src(PVS_SRC_INPUT, i, SWZ_XYZW));
        reg(m, R_VAP_PVS_UPLOAD_DATA, vs_src(PVS_SRC_INPUT, i, SWZ_0000));
        reg(m, R_VAP_PVS_UPLOAD_DATA, vs_src(PVS_SRC_INPUT, i, SWZ_0000));
    }
    reg(m, R_VAP_PVS_CODE_CNTL_0, 0 | 2 << 20);
}

#define ARG3(a, b, c)       ((a) | (b) << 7 | (c) << 14)

/* one ALU instruction, reading sources rgb[] and alpha[], writing target 0 */
static void set_alu(Machine *m, int i, const uint32_t v[4])
{
    reg(m, R_US_ALU_RGB_ADDR_0 + 4 * i, v[0]);
    reg(m, R_US_ALU_ALPHA_ADDR_0 + 4 * i, v[1]);
    reg(m, R_US_ALU_RGB_INST_0 + 4 * i, v[2]);
    reg(m, R_US_ALU_ALPHA_INST_0 + 4 * i, v[3]);
}

/* color = temporary t */
static void set_alu_output(Machine *m, int i, unsigned t)
{
    set_alu(m, i, (uint32_t[]) {
        t | 7 << 26, t | 1 << 24,
        ARG3(0, US_RGB_ONE, US_RGB_ZERO) | US_RGB_MAD << 23,
        ARG3(US_A_ALPHA0, US_A_ONE, US_A_ZERO) | US_A_MAD << 23,
    });
}

static void set_fragment_program(Machine *m, unsigned ntex, unsigned nalu)
{
    reg(m, R_US_CONFIG, ntex ? US_FIRST_NODE_HAS_TEX : 0);
    reg(m, R_US_CODE_OFFSET, 0);
    reg(m, R_US_CODE_ADDR_0 + 12, (nalu - 1) << 6 | (ntex ? ntex - 1 : 0) << 17);
}

/* ---- draws ---- */

static void set_defaults(Machine *m)
{
    memset(&m->st, 0, sizeof(m->st));

    /* position, colour and texture coordinates in the packet */
    reg(m, R_VAP_VTX_SIZE, 12);
    reg(m, R_VAP_PROG_STREAM_CNTL_0, 3 | (3 | 1 << 8) << 16);
    reg(m, R_VAP_PROG_STREAM_CNTL_0 + 4, 3 | 2 << 8 | 1 << 13);
    for (int i = 0; i < 2; i++) {
        reg(m, R_VAP_PROG_STREAM_CNTL_EXT_0 + 4 * i, 0xf688f688);
    }
    set_vertex_program(m);
    reg(m, R_VAP_OUTPUT_VTX_FMT_0, 1 | 1 << 1);
    reg(m, R_VAP_OUTPUT_VTX_FMT_1, 4);
    reg(m, R_VAP_VTE_CNTL, 0x3f | VTX_W0_FMT);
    regf(m, R_SE_VPORT_XSCALE, W / 2);
    regf(m, R_SE_VPORT_XSCALE + 4, W / 2);
    regf(m, R_SE_VPORT_XSCALE + 8, -H / 2);
    regf(m, R_SE_VPORT_XSCALE + 12, H / 2);
    regf(m, R_SE_VPORT_XSCALE + 16, 0.5);
    regf(m, R_SE_VPORT_XSCALE + 20, 0.5);
    reg(m, R_GA_COLOR_CONTROL, 0xaaaa);

    /* temporary 0 = texture coordinates, 1 = colour */
    reg(m, R_RS_INST_COUNT, 0);
    reg(m, R_RS_IP_0, 0 | SWZ_XYZW);
    reg(m, R_RS_INST_0, 0 | 1 << 3 | 0 << 6 | 0 << 11 | 1 << 14 | 1 << 17);

    reg(m, R_SC_SCISSORS_TL, SC_COORD_OFFSET | SC_COORD_OFFSET << 13);
    reg(m, R_SC_SCISSORS_BR, (SC_COORD_OFFSET + W - 1) |
                             (SC_COORD_OFFSET + H - 1) << 13);
    reg(m, R_SC_CLIP_RULE, 0xffff);
    reg(m, R_RB3D_COLOROFFSET0, COLOR);
    reg(m, R_RB3D_COLORPITCH0, W | CF_ARGB8888 << 21);
    reg(m, R_RB3D_COLOR_CHANNEL_MASK, 0xf);
    reg(m, R_US_OUT_FMT_0, OF_C4_8 | 3 << 8 | 2 << 10 | 1 << 12 | 0 << 14);
    for (int i = 1; i < 4; i++) {
        reg(m, R_US_OUT_FMT_0 + 4 * i, OF_UNUSED);
    }
    reg(m, R_ZB_DEPTHOFFSET, DEPTH);
    reg(m, R_ZB_DEPTHPITCH, W);
    reg(m, R_ZB_FORMAT, 2);
}

typedef struct Vertex {
    float pos[4], color[4], tex[4];
} Vertex;

static const char *draw_data(Machine *m, unsigned prim, unsigned walk,
                             const Vertex *v, unsigned n)
{
    R300DrawEnv env = {
        .opaque = m, .read = env_read, .to_vram = env_to_vram,
        .target_to_vram = env_to_vram,
        .gpu_vertex_shading = m->ops->gpu_vertex_shading,
    };
    const char *err;
    R300Draw d;

    err = r300_draw_build(&m->st, &env,
                          prim | walk << 4 | n << 16,
                          (const uint32_t *)v, v ? n * sizeof(*v) / 4 : 0, &d);
    if (!err) {
        for (int i = 0; i < R300_NUM_TEX; i++) {
            d.tex[i].version = m->version;
        }
        m->ops->draw(m->r, &d);
        r300_draw_clear(&d);
    }
    return err;
}

static const char *draw(Machine *m, unsigned prim, const Vertex *v, unsigned n)
{
    return draw_data(m, prim, VF_WALK_VERTEX_EMBEDDED, v, n);
}

/* the whole target, with depth z and corners of different colours */
static const char *draw_quad(Machine *m, float z)
{
    const Vertex v[4] = {
        { { -1, 1, z, 1 }, { 1, 0, 0, 1 }, { 0, 0, 0, 1 } },
        { { 1, 1, z, 1 }, { 0, 1, 0, 0.7 }, { 1, 0, 0, 1 } },
        { { 1, -1, z, 1 }, { 0, 0, 1, 0.3 }, { 1, 1, 0, 1 } },
        { { -1, -1, z, 1 }, { 1, 1, 1, 0 }, { 0, 1, 0, 1 } },
    };

    return draw(m, 13, v, 4);
}

static uint32_t pixel(Machine *m, int x, int y)
{
    m->ops->finish(m->r);
    return ldl_le_p(m->vram + COLOR + (y * W + x) * 4);
}

/* ---- interpreters ---- */

static void test_vs_math(void)
{
    static const struct {
        unsigned op;
        float a, b, c, want[4];
    } t[] = {
        { ME_RECIP_DX, 4, 0, 0, { 0.25, 0.25, 0.25, 0.25 } },
        { ME_RECIP_FF, 0, 0, 0, { 0, 0, 0, 0 } },
        { ME_RECIP_SQRT_DX, -16, 0, 0, { 0.25, 0.25, 0.25, 0.25 } },
        { ME_EXP_BASE2_DX, 2.5, 0, 0, { 4, 0.5, 5.656854, 1 } },
        { ME_LOG_BASE2_DX, 12, 0, 0, { 3, 1.5, 3.584963, 1 } },
        { ME_POWER_FUNC_FF, 3, 0, 2, { 9, 9, 9, 9 } },
        { ME_LIGHT_COEFF_DX, 0.5, 0.25, 2, { 1, 0.25, 0.25, 1 } },
        { ME_LIGHT_COEFF_DX, 0.5, -1, 2, { 1, 0, 0, 1 } },
        { ME_POWER_FUNC_FF, 0, 0, -1,
          { INFINITY, INFINITY, INFINITY, INFINITY } },
        { ME_MULTIPLY, 0, INFINITY, 0, { 0, 0, 0, 0 } },
    };
    uint32_t code[R300_PVS_INSTS][4] = { 0 };
    float consts[R300_PVS_CONSTS][4] = { 0 };
    float in[R300_PVS_INPUTS][4] = { 0 }, out[R300_PVS_OUTPUTS][4];
    R300VsProgram p = { .code = code, .consts = consts };

    for (int i = 0; i < ARRAY_SIZE(t); i++) {
        uint64_t budget = 10;

        in[0][3] = t[i].a;
        in[1][3] = t[i].b;
        in[2][3] = t[i].c;
        code[0][0] = vs_dst(t[i].op, PVS_DST_OUT, 0, 0xf) | PVS_DST_MATH;
        for (int k = 0; k < 3; k++) {
            code[0][1 + k] = vs_src(PVS_SRC_INPUT, k, SWZ_XYZW);
        }
        r300_vs_run(&p, in, out, &budget);
        for (int k = 0; k < 4; k++) {
            if (isinf(t[i].want[k])) {
                g_assert_true(isinf(out[0][k]));
            } else {
                g_assert_cmpfloat_with_epsilon(out[0][k], t[i].want[k], 1e-5);
            }
        }
        g_assert_cmpint(budget, ==, 9);
    }
}

static void test_vs_flow(void)
{
    uint32_t code[R300_PVS_INSTS][4] = { 0 };
    float consts[R300_PVS_CONSTS][4] = { { 1, 1, 1, 1 } };
    float in[R300_PVS_INPUTS][4] = { 0 }, out[R300_PVS_OUTPUTS][4] = { 0 };
    R300VsProgram p = { .code = code, .consts = consts, .last = 2 };
    uint64_t budget = 1000;

    /* t0 = 0; loop 5 times: t0 += 1; o0 = t0 */
    code[0][0] = vs_dst(VE_MULTIPLY, PVS_DST_TEMP, 0, 0xf);
    code[1][0] = vs_dst(VE_ADD, PVS_DST_TEMP, 0, 0xf);
    code[1][1] = vs_src(PVS_SRC_TEMP, 0, SWZ_XYZW);
    code[1][2] = vs_src(PVS_SRC_CONST, 0, SWZ_XYZW);
    code[2][0] = vs_dst(VE_ADD, PVS_DST_OUT, 0, 0xf);
    code[2][1] = vs_src(PVS_SRC_TEMP, 0, SWZ_XYZW);
    code[2][2] = vs_src(PVS_SRC_TEMP, 0, SWZ_0000);
    p.fc_opc = PVS_FC_LOOP;
    p.fc_addrs[0] = 0 | 5 << 8 | 1 << 16 | 1 << 24;
    r300_vs_run(&p, in, out, &budget);
    g_assert_cmpfloat(out[0][0], ==, 5);

    /* an endless loop ends with the budget */
    p.fc_opc = PVS_FC_JUMP;
    p.fc_addrs[0] = 1 | 1 << 8;
    r300_vs_run(&p, in, out, &budget);
    g_assert_cmpint(budget, ==, 0);
}

static void test_tex_layout(void)
{
    Machine m = { 0 };
    R300Texture t;

    /* 256x256 RGBA8, tiled both ways, all levels: as Mac OS X places them */
    static const uint32_t off[] = { 0, 0x40000, 0x50000, 0x54000, 0x55000,
                                    0x55400, 0x55500, 0x55540, 0x55560 };
    reg(&m, R_TX_FORMAT0_0, 255 | 255 << 11 | 8 << 26);
    reg(&m, R_TX_FORMAT1_0, TXF_W8Z8Y8X8);
    reg(&m, R_TX_OFFSET_0, 0xc);
    g_assert_true(r300_tex_setup(&m.st, 0, &t));
    g_assert_cmpint(t.levels, ==, 9);
    for (int i = 0; i < 9; i++) {
        g_assert_cmphex(t.level_off[i], ==, off[i]);
    }

    /* the largest numbers the registers can hold are refused, not wrapped */
    reg(&m, R_TX_FORMAT0_0, ~TX_PITCH_EN);
    reg(&m, R_TX_FORMAT1_0, TXF_32F_32F_32F_32F | 1 << 25);
    g_assert_false(r300_tex_setup(&m.st, 0, &t));
}

static void test_tex_dxt(void)
{
    /* red to blue, one row of each code; alpha 0 and 255 in the first texels */
    static const uint8_t block[16] = {
        0, 255, 0x08, 0, 0, 0, 0, 0,
        0x00, 0xf8, 0x1f, 0x00, 0x00, 0x55, 0xaa, 0xff,
    };
    R300Texture t = { .format = TXF_DXT5, .levels = 1, .width = 4, .height = 4,
                      .level_pitch = { 16 } };
    float c[4][4];

    r300_tex_decode_row(&t, block, 0, 0, 4, c);
    g_assert_cmpfloat(c[0][0], ==, 1);
    g_assert_cmpfloat(c[0][3], ==, 0);
    g_assert_cmpfloat(c[1][3], ==, 1);
    r300_tex_decode_row(&t, block, 0, 1, 4, c);
    g_assert_cmpfloat(c[0][2], ==, 1);
    r300_tex_decode_row(&t, block, 0, 2, 4, c);
    g_assert_cmpfloat_with_epsilon(c[0][0], 2 / 3.0, 1e-5);
    g_assert_cmpfloat_with_epsilon(c[0][2], 1 / 3.0, 1e-5);
}

/* ---- renderers against known pictures ---- */

static void test_draw(gconstpointer data)
{
    Machine m = { 0 };
    const float s = 2.0f / W;

    if (!machine_init(&m, data)) {
        g_test_skip("no such renderer on this host");
        machine_exit(&m);
        return;
    }
    set_defaults(&m);
    set_alu_output(&m, 0, 1);
    set_fragment_program(&m, 0, 1);
    g_assert_null(draw_quad(&m, 0));
    /* near the corners, as ARGB */
    g_assert_cmphex(pixel(&m, 0, 0) >> 28, ==, 0xf);
    g_assert_cmphex((pixel(&m, 0, 0) >> 16) & 0xff, >=, 0xf8);
    g_assert_cmphex((pixel(&m, W - 1, 0) >> 8) & 0xff, >=, 0xf8);
    g_assert_cmphex(pixel(&m, W - 1, H - 1) & 0xff, >=, 0xf8);

    /* a triangle covers the pixels whose centres are inside */
    memset(m.vram, 0, VRAM_SIZE);
    {
        const Vertex v[3] = {
            { { -1, 1, 0, 1 }, { 1, 1, 1, 1 } },
            { { -1 + 4 * s, 1, 0, 1 }, { 1, 1, 1, 1 } },
            { { -1, 1 - 4 * s, 0, 1 }, { 1, 1, 1, 1 } },
        };
        g_assert_null(draw(&m, 4, v, 3));
    }
    for (int y = 0; y < 5; y++) {
        for (int x = 0; x < 5; x++) {
            /* those on the diagonal are for the tie-break to decide */
            if (x + y != 3) {
                g_assert_cmphex(pixel(&m, x, y), ==, x + y < 3 ? ~0u : 0);
            }
        }
    }

    /* scissor */
    memset(m.vram, 0, VRAM_SIZE);
    reg(&m, R_SC_SCISSORS_TL, (SC_COORD_OFFSET + 10) | (SC_COORD_OFFSET + 5) << 13);
    reg(&m, R_SC_SCISSORS_BR, (SC_COORD_OFFSET + 20) | (SC_COORD_OFFSET + 7) << 13);
    g_assert_null(draw_quad(&m, 0));
    for (int y = 0; y < 16; y++) {
        for (int x = 0; x < 32; x++) {
            g_assert_cmpint(pixel(&m, x, y) != 0, ==,
                            x >= 10 && x <= 20 && y >= 5 && y <= 7);
        }
    }

    /* rows of eight bytes, less than what GPUs align linear textures to */
    set_defaults(&m);
    memset(m.vram, 0, VRAM_SIZE);
    set_alu_output(&m, 0, 1);
    set_fragment_program(&m, 0, 1);
    reg(&m, R_RB3D_COLORPITCH0, 2 | CF_ARGB8888 << 21);
    g_assert_null(draw_quad(&m, 0));
    for (int i = 0; i < W * H; i++) {
        g_assert_cmpint(pixel(&m, i % W, i / W) != 0, ==, i < 2 * H);
    }

    /* positions as signed bytes */
    set_defaults(&m);
    memset(m.vram, 0, VRAM_SIZE);
    set_alu_output(&m, 0, 1);
    set_fragment_program(&m, 0, 1);
    reg(&m, R_VAP_PROG_STREAM_CNTL_0,
        4 | 3u << 14 | (3 | 3 << 4 | 1 << 8) << 16);
    {
        Vertex v[4] = { 0 };

        for (int i = 0; i < 4; i++) {
            static const uint32_t xy[] = { 0x7f81, 0x7f7f, 0x817f, 0x8181 };

            stl_he_p(&v[i].pos[0], 0x7f000000 | xy[i]);
            v[i].color[0] = v[i].color[3] = 1;
        }
        g_assert_null(draw(&m, 13, v, 4));
    }
    for (int i = 0; i < W * H; i++) {
        g_assert_cmphex(pixel(&m, i % W, i / W), ==, 0xffff0000);
    }
    machine_exit(&m);
}

/*
 * The guest asks for swapped vertices: this is for those on the bus, while
 * those in VRAM have been swapped on their way there.
 */
static void test_arrays(gconstpointer data)
{
    static const float pos[4][4] = {
        { -1, 1, 0, 1 }, { 1, 1, 0, 1 }, { 1, -1, 0, 1 }, { -1, -1, 0, 1 },
    };
    static const float color[4] = { 1, 0, 1, 1 };
    const uint32_t vram = TEXTURES, bus = TEXTURES + 64 * KiB;
    Machine m = { .bus = bus };

    if (!machine_init(&m, data)) {
        g_test_skip("no such renderer on this host");
        machine_exit(&m);
        return;
    }
    set_defaults(&m);
    set_alu_output(&m, 0, 1);
    set_fragment_program(&m, 0, 1);
    for (int i = 0; i < 4; i++) {
        for (int c = 0; c < 4; c++) {
            uint32_t p, q;

            memcpy(&p, &pos[i][c], 4);
            memcpy(&q, &color[c], 4);
            stl_le_p(m.vram + vram + (4 * i + c) * 4, p);
            stl_be_p(m.vram + bus + (4 * i + c) * 4, q);
        }
    }
    reg(&m, R_VAP_CNTL_STATUS, 2);
    reg(&m, R_VAP_VTX_NUM_ARRAYS, 3);
    reg(&m, R_VAP_VTX_NUM_ARRAYS + 4, 0x0404 | 0x0404u << 16);
    reg(&m, R_VAP_VTX_NUM_ARRAYS + 8, vram);
    reg(&m, R_VAP_VTX_NUM_ARRAYS + 12, bus);
    reg(&m, R_VAP_VTX_NUM_ARRAYS + 16, 0x0404);
    reg(&m, R_VAP_VTX_NUM_ARRAYS + 20, vram);
    g_assert_null(draw_data(&m, 13, VF_WALK_VERTEX_LIST, NULL, 4));
    g_assert_cmphex(pixel(&m, 0, 0), ==, 0xffff00ff);
    g_assert_cmphex(pixel(&m, W / 2, H / 2), ==, 0xffff00ff);
    machine_exit(&m);
}

static void test_depth(gconstpointer data)
{
    Machine m = { 0 };

    if (!machine_init(&m, data)) {
        g_test_skip("no such renderer on this host");
        machine_exit(&m);
        return;
    }
    set_defaults(&m);
    set_alu_output(&m, 0, 1);
    set_fragment_program(&m, 0, 1);
    memset(m.vram + DEPTH, 0xff, W * H * 4);
    /* less than; stencil: always, replace on pass */
    reg(&m, R_ZB_CNTL, ZB_STENCIL_ENABLE | ZB_Z_ENABLE | ZB_Z_WRITE_ENABLE);
    reg(&m, R_ZB_ZSTENCILCNTL, 1 | 7 << 3 | 2 << 9);
    reg(&m, R_ZB_STENCILREFMASK, 0x5a | 0xff << 8 | 0xff << 16);
    g_assert_null(draw_quad(&m, 0));
    m.ops->finish(m.r);
    /* z = 0.5 of 24 bits */
    g_assert_cmphex((uint32_t)ldl_le_p(m.vram + DEPTH), ==, 0x8000005a);

    /* further away: nothing changes, and nothing is counted */
    memset(m.vram + COLOR, 0, W * H * 4);
    g_assert_null(draw_quad(&m, 0.5));
    g_assert_cmphex(pixel(&m, 5, 5), ==, 0);
    g_assert_cmphex((uint32_t)ldl_le_p(m.vram + DEPTH), ==, 0x8000005a);

    /* nearer */
    reg(&m, R_ZB_STENCILREFMASK, 0x11 | 0xff << 8 | 0x0f << 16);
    g_assert_null(draw_quad(&m, -0.5));
    g_assert_cmphex(pixel(&m, 5, 5), !=, 0);
    g_assert_cmphex((uint32_t)ldl_le_p(m.vram + DEPTH), ==, 0x40000051);
    machine_exit(&m);
}

static void test_limits(void)
{
    Machine m = { 0 };
    R300DrawEnv env = { .opaque = &m, .read = env_read,
                        .to_vram = env_to_vram,
                        .target_to_vram = env_to_vram };
    R300Draw d;

    machine_init(&m, &r300_soft_ops);
    set_defaults(&m);
    set_alu_output(&m, 0, 1);
    set_fragment_program(&m, 0, 1);

    /* a target that runs past the end of memory is cut off */
    reg(&m, R_SC_SCISSORS_BR, 0x3ffffff);
    reg(&m, R_RB3D_COLOROFFSET0, VRAM_SIZE - W * 4 * 3 - 32);
    g_assert_null(draw_quad(&m, 0));
    reg(&m, R_RB3D_COLOROFFSET0, VRAM_SIZE);
    g_assert_nonnull(draw_quad(&m, 0));

    /* fewer vertices or indices than the packet says */
    reg(&m, R_RB3D_COLOROFFSET0, COLOR);
    g_assert_nonnull(r300_draw_build(&m.st, &env, 4 | 3 << 4 | 300 << 16,
                                     (uint32_t[36]) { 0 }, 36, &d));
    g_assert_nonnull(r300_draw_build(&m.st, &env, 4 | 1 << 4 | 300 << 16,
                                     (uint32_t[36]) { 0 }, 36, &d));
    /* vertex arrays outside of memory */
    reg(&m, R_VAP_VTX_NUM_ARRAYS, 1);
    reg(&m, R_VAP_VTX_NUM_ARRAYS + 4, 4 | 4 << 8);
    reg(&m, R_VAP_VTX_NUM_ARRAYS + 8, 0xfffffff0);
    g_assert_nonnull(r300_draw_build(&m.st, &env, 4 | 2 << 4 | 3 << 16, NULL, 0,
                                     &d));
    /* a program that runs past its memory */
    reg(&m, R_US_CODE_ADDR_0 + 12, 63 | 63 << 6);
    g_assert_nonnull(draw_quad(&m, 0));
    machine_exit(&m);
}

/* A texture with more texels than pixels uses the filter for minification. */
static void test_filter(gconstpointer data)
{
    Machine m = { 0 };

    if (!machine_init(&m, data)) {
        g_test_skip("no such renderer on this host");
        machine_exit(&m);
        return;
    }
    for (int i = 0; i < 256 * 256; i++) {
        stl_le_p(m.vram + TEXTURES + 4 * i, i & 1 ? 0xffffffff : 0);
    }
    for (int min = 1; min <= 2; min++) {
        set_defaults(&m);
        reg(&m, R_TX_FILTER0_0, 2 | 2 << 3 | 2 << 6 | (3 - min) << 9 | min << 11);
        reg(&m, R_TX_FORMAT0_0, 255 | 255 << 11);
        reg(&m, R_TX_FORMAT1_0, TXF_W8Z8Y8X8 | 3 << 9 | 0 << 12 | 1 << 15 |
                                2 << 18);
        reg(&m, R_TX_OFFSET_0, TEXTURES);
        reg(&m, R_TX_ENABLE, 1);
        reg(&m, R_US_TEX_INST_0, 0 | 1 << 6 | US_TEX_LD << 15);
        set_alu_output(&m, 0, 1);
        set_fragment_program(&m, 1, 1);
        g_assert_null(draw_quad(&m, 0));
        for (int x = 1; x < W - 1; x++) {
            uint32_t v = pixel(&m, x, 9) & 0xff;

            /* four texels per pixel, sampled between two of them */
            if (min == 1) {
                g_assert_true(v == 0 || v == 0xff);
            } else {
                g_assert_cmpint(v, >, 0x70);
                g_assert_cmpint(v, <, 0x90);
            }
        }
    }
    machine_exit(&m);
}

static uint32_t rnd(uint32_t n)
{
    return (uint32_t)g_test_rand_int() % n;
}

/* Planes that make no sense do not make a polygon grow without end. */
static void test_clip(void)
{
    Machine m = { 0 };

    g_assert_true(machine_init(&m, &r300_soft_ops));
    for (int i = 0; i < 20000; i++) {
        Vertex v[3];

        set_defaults(&m);
        set_alu_output(&m, 0, 1);
        set_fragment_program(&m, 0, 1);
        reg(&m, R_VAP_CLIP_CNTL, 0x3f);
        for (int k = 0; k < 6 * 4; k++) {
            float f = ldexpf(g_test_rand_double_range(-1, 1),
                             rnd(2) ? 0 : 100 + rnd(29));

            memcpy(&m.st.pvs[R300_PVS_UCP + k / 4][k % 4], &f, 4);
        }
        for (int k = 0; k < 3; k++) {
            /* in front of the other planes, but with any distance to these */
            float w = ldexpf(1, rnd(2) ? 0 : 100 + rnd(28));

            v[k] = (Vertex) { { 0, 0, w / 2, w }, { 1, 1, 1, 1 } };
            v[k].pos[0] = w * g_test_rand_double_range(-1, 1);
            v[k].pos[1] = w * g_test_rand_double_range(-1, 1);
        }
        draw(&m, 4, v, 3);
    }
    machine_exit(&m);
}

/* ---- random states: a GPU renderer against the reference ---- */

/* registers of the same value on both machines */
static void reg2(Machine m[2], uint32_t addr, uint32_t val)
{
    reg(&m[0], addr, val);
    reg(&m[1], addr, val);
}

static uint32_t float24(float f)
{
    uint32_t v;

    memcpy(&v, &f, 4);
    return !(v & 0x7fffffff) ? 0 :
           (v >> 31) << 23 | (((v >> 23) & 0xff) - 127 + 63) << 16 |
           ((v >> 7) & 0xffff);
}

static void random_program(Machine m[2], unsigned ntex, unsigned nalu)
{
    static const uint8_t rgb_ops[] = { 0, 0, 1, 2, 3, 4, 5, 7, 8, 9, 10 };
    static const uint8_t alpha_ops[] = { 0, 0, 1, 2, 3, 5, 6, 7, 8 };

    for (int i = 0; i < 32 * 4; i++) {
        reg2(m, R_PFS_PARAM_0_X + 4 * i,
             float24((float)g_test_rand_double_range(-2, 2)));
    }
    for (int i = 0; i < ntex; i++) {
        /* only from the interpolated coordinates, into temporaries 2 up */
        unsigned op = rnd(8) ? US_TEX_LD : US_TEX_PROJ;

        reg2(m, R_US_TEX_INST_0 + 4 * i, 0 | (2 + i) << 6 | i << 11 | op << 15);
    }
    for (int i = 0; i < nalu; i++) {
        uint32_t v[4] = { 0 };
        unsigned dst = 1 + rnd(6);

        for (int k = 0; k < 3; k++) {
            v[0] |= (rnd(2) ? rnd(7) : US_SRC_CONST | rnd(32)) << (6 * k);
            v[1] |= (rnd(2) ? rnd(7) : US_SRC_CONST | rnd(32)) << (6 * k);
            v[2] |= rnd(32) << (7 * k) | rnd(4) << (7 * k + 5);
            v[3] |= rnd(19) << (7 * k) | rnd(4) << (7 * k + 5);
        }
        v[0] |= dst << 18 | rnd(8) << 23;
        v[1] |= dst << 18 | rnd(2) << 23;
        /* clamped, so that rounding errors do not grow */
        v[2] |= rnd(4) << 21 | rgb_ops[rnd(ARRAY_SIZE(rgb_ops))] << 23 |
                rnd(7) << 27 | 1 << 30;
        v[3] |= rnd(4) << 21 | alpha_ops[rnd(ARRAY_SIZE(alpha_ops))] << 23 |
                rnd(7) << 27 | 1 << 30;
        for (int k = 0; k < 2; k++) {
            set_alu(&m[k], i, v);
        }
    }
    for (int k = 0; k < 2; k++) {
        set_alu_output(&m[k], nalu, 1 + rnd(1));
        set_fragment_program(&m[k], ntex, nalu + 1);
    }
}

static void random_texture(Machine m[2], unsigned unit)
{
    /* not DXT: what hosts decode differs a little, which programs amplify */
    static const uint8_t formats[] = {
        TXF_X8, TXF_X16, TXF_Y4X4, TXF_Y8X8, TXF_Y16X16, TXF_Z3Y3X2, TXF_Z5Y6X5,
        TXF_Z6Y5X5, TXF_Z11Y11X10, TXF_Z10Y11X11, TXF_W4Z4Y4X4, TXF_W1Z5Y5X5,
        TXF_W8Z8Y8X8, TXF_W8Z8Y8X8, TXF_W8Z8Y8X8, TXF_W2Z10Y10X10,
        TXF_W16Z16Y16X16, TXF_CXV8U8,
        TXF_AVYU444, TXF_VYUY422, TXF_YVYU422,
    };
    static const uint8_t wraps[] = { 0, 1, 2, 3, 4, 5, 6 };
    unsigned fmt = formats[rnd(ARRAY_SIZE(formats))];
    unsigned dim = rnd(6) ? 0 : 1 + rnd(2);
    unsigned w = 4u << rnd(5), h = dim == 2 ? w : 4u << rnd(5), levels = 0;
    unsigned mag = 1 + rnd(2), swz = 0;
    uint32_t f1;

    if (rnd(3) == 0) {
        levels = 1 + rnd(5);
    }
    if (dim == 2) {
        mag = 1;        /* host GPUs filter across the edges of a cube */
    }
    for (int i = 0; i < 4; i++) {
        swz |= rnd(6) << (9 + 3 * i);
    }
    f1 = fmt | swz | dim << 25;
    if (fmt == TXF_W8Z8Y8X8 && rnd(8) == 0) {
        f1 |= rnd(2) ? 0xf << 5 : TXF1_GAMMA;
    }
    if (fmt >= TXF_AVYU444 && rnd(2)) {
        f1 |= TXF1_YUV_TO_RGB;
    }
    reg2(m, R_TX_FILTER0_0 + 4 * unit,
         wraps[rnd(7)] | wraps[rnd(7)] << 3 | wraps[rnd(3)] << 6 | mag << 9 |
         mag << 11 | rnd(3) << 13);
    reg2(m, R_TX_FILTER1_0 + 4 * unit, 0);
    reg2(m, R_TX_FORMAT0_0 + 4 * unit,
         (w - 1) | (h - 1) << 11 | (dim == 1 ? 2 : 0) << 22 | levels << 26);
    reg2(m, R_TX_FORMAT1_0 + 4 * unit, f1);
    reg2(m, R_TX_OFFSET_0 + 4 * unit, TEXTURES + rnd(64) * 4096);
    reg2(m, R_TX_BORDER_COLOR_0 + 4 * unit, g_test_rand_int());
}

static void random_pixel_ops(Machine m[2])
{
    static const uint8_t factors[] = { 32, 33, 34, 35, 36, 37, 38, 39, 40, 41,
                                       42, 43, 44, 45, 46 };
    uint32_t bl[2], blend = 0;

    for (int i = 0; i < 2; i++) {
        bl[i] = rnd(8) << 12 | factors[rnd(ARRAY_SIZE(factors))] << 16 |
                factors[rnd(ARRAY_SIZE(factors))] << 24;
    }
    if (rnd(2)) {
        blend = 1 | rnd(2) << 1 | 4;
    }
    reg2(m, R_RB3D_CBLEND, bl[0] | blend);
    reg2(m, R_RB3D_ABLEND, bl[1]);
    reg2(m, R_RB3D_BLEND_COLOR, g_test_rand_int());
    reg2(m, R_RB3D_COLOR_CHANNEL_MASK, rnd(4) ? 0xf : rnd(16));
    reg2(m, R_RB3D_ROPCNTL, rnd(8) ? 0 : 4 | rnd(16) << 8);
    reg2(m, R_FG_ALPHA_FUNC, rnd(4) ? 0 : 1 << 11 | rnd(8) << 8 | rnd(256));
    reg2(m, R_FG_FOG_BLEND, rnd(6) ? 0 : 1 | rnd(4) << 1);
    reg2(m, R_FG_FOG_FACTOR, rnd(1024));
    reg2(m, R_GB_SELECT, rnd(6));
    reg2(m, R_GA_FOG_SCALE, 0x3f800000);
    reg2(m, R_SC_CLIP_RULE, rnd(4) ? 0xffff : g_test_rand_int() & 0xffff);
    for (int i = 0; i < 4; i++) {
        uint32_t x = SC_COORD_OFFSET + rnd(W), y = SC_COORD_OFFSET + rnd(H);

        reg2(m, R_SC_CLIPRECT_TL_0 + 8 * i, x | y << 13);
        reg2(m, R_SC_CLIPRECT_TL_0 + 8 * i + 4, (x + rnd(W)) | (y + rnd(H)) << 13);
    }
    if (rnd(3) == 0) {
        reg2(m, R_ZB_CNTL, rnd(32));
        reg2(m, R_ZB_ZSTENCILCNTL, g_test_rand_int() & 0x7ffffff);
        reg2(m, R_ZB_STENCILREFMASK, g_test_rand_int() & 0xffffff);
        reg2(m, R_ZB_FORMAT, rnd(4) ? 2 : 0);
    } else {
        reg2(m, R_ZB_CNTL, 0);
    }
}

static void random_target(Machine m[2])
{
    static const struct {
        uint8_t cf, of;
    } fmt[] = {
        { CF_ARGB8888, OF_C4_8 }, { CF_ARGB8888, OF_C4_8 }, { CF_RGB565, 0 },
        { CF_ARGB1555, 0 }, { CF_ARGB4444, 0 }, { CF_I8, 0 }, { CF_UV88, 0 },
        { CF_ARGB16161616, OF_C4_16 }, { CF_ARGB16161616, OF_C4_16_FP },
        { CF_ARGB8888, OF_C2_16 }, { CF_ARGB32323232, OF_C4_32_FP },
    };
    int i = rnd(2) ? 0 : rnd(ARRAY_SIZE(fmt));
    uint32_t sel = rnd(4) ? 3 << 8 | 2 << 10 | 1 << 12 : rnd(256) << 8;

    reg2(m, R_RB3D_COLORPITCH0, W | fmt[i].cf << 21);
    reg2(m, R_US_OUT_FMT_0, fmt[i].of | sel);
}

static unsigned target_channels(Machine *m, float *out)
{
    /* the pixels as floats, whatever they are */
    unsigned cf = COLORPITCH_FORMAT(r300_reg(&m->st, R_RB3D_COLORPITCH0));
    const uint8_t *p = m->vram + COLOR;
    unsigned n = 0;

    for (int i = 0; i < W * H; i++) {
        uint32_t v = lduw_le_p(p + 2 * i);

        switch (cf) {
        case CF_ARGB32323232:
            for (int k = 0; k < 4; k++, n++) {
                memcpy(&out[n], p + 16 * i + 4 * k, 4);
            }
            break;
        case CF_ARGB16161616:
            for (int k = 0; k < 4; k++) {
                v = lduw_le_p(p + 8 * i + 2 * k);
                if ((r300_reg(&m->st, R_US_OUT_FMT_0) & 0x1f) == OF_C4_16) {
                    out[n++] = v / 65535.0f;
                } else {
                    out[n++] = (v & 0x8000 ? -1 : 1) *
                               ldexpf((v & 0x3ff) | (v & 0x7c00 ? 0x400 : 0),
                                      MAX((v >> 10) & 0x1f, 1) - 25);
                }
            }
            break;
        case CF_RGB565:
            out[n++] = (v & 31) / 31.0f;
            out[n++] = ((v >> 5) & 63) / 63.0f;
            out[n++] = (v >> 11) / 31.0f;
            break;
        case CF_ARGB1555:
            out[n++] = (v & 31) / 31.0f;
            out[n++] = ((v >> 5) & 31) / 31.0f;
            out[n++] = ((v >> 10) & 31) / 31.0f;
            break;
        case CF_ARGB4444:
            for (int k = 0; k < 4; k++) {
                out[n++] = ((v >> (4 * k)) & 15) / 15.0f;
            }
            break;
        case CF_I8:
            out[n++] = p[i] / 255.0f;
            break;
        case CF_UV88:
            out[n++] = (v & 255) / 255.0f;
            out[n++] = (v >> 8) / 255.0f;
            break;
        default:
            if ((r300_reg(&m->st, R_US_OUT_FMT_0) & 0x1f) == OF_C2_16) {
                out[n++] = lduw_le_p(p + 4 * i) / 65535.0f;
                out[n++] = lduw_le_p(p + 4 * i + 2) / 65535.0f;
                break;
            }
            for (int k = 0; k < 4; k++) {
                out[n++] = p[4 * i + k] / 255.0f;
            }
            break;
        }
    }
    return n;
}

static void compare_targets(Machine m[2], unsigned iteration)
{
    static float a[W * H * 4], b[W * H * 4];
    unsigned n, bad = 0;
    float tolerance;

    switch (COLORPITCH_FORMAT(r300_reg(&m[0].st, R_RB3D_COLORPITCH0))) {
    case CF_ARGB4444:
        tolerance = 1.01f / 15;         /* ties may go either way */
        break;
    case CF_ARGB1555:
    case CF_RGB565:
        tolerance = 1.01f / 31;
        break;
    default:
        tolerance = 2.55f / 255;
        break;
    }
    m[1].ops->finish(m[1].r);
    n = target_channels(&m[0], a);
    target_channels(&m[1], b);
    for (unsigned i = 0; i < n; i++) {
        float d = fabsf(a[i] - b[i]);

        /* both not a number is fine too */
        bad += d > tolerance && !(isnan(a[i]) && isnan(b[i]));
    }
    for (int i = 0; i < W * H; i++) {
        uint32_t za = ldl_le_p(m[0].vram + DEPTH + 4 * i);
        uint32_t zb = ldl_le_p(m[1].vram + DEPTH + 4 * i);

        if (r300_reg(&m[0].st, R_ZB_FORMAT) < 2) {
            /* two pixels of 16 bits */
            bad += abs((int)(za & 0xffff) - (int)(zb & 0xffff)) > 1;
            bad += abs((int)(za >> 16) - (int)(zb >> 16)) > 1;
        } else {
            bad += llabs((int64_t)za - zb) > 0x400;
        }
    }
    if (bad > n / 50) {
        g_test_message("iteration %u: %u of %u channels differ", iteration, bad,
                       n);
        for (uint32_t r = 0x4000; r < 0x5000; r += 4) {
            if (r300_reg(&m[0].st, r) &&
                (r < R_PFS_PARAM_0_X || r >= R_RB3D_CCTL)) {
                g_test_message("  %04x: %08x", r, r300_reg(&m[0].st, r));
            }
        }
        g_test_fail();
    }
}

static void test_random(gconstpointer data)
{
    Machine m[2] = { { 0 } };
    unsigned n = g_test_slow() ? 2000 : 100;

    if (!machine_init(&m[0], &r300_soft_ops) || !machine_init(&m[1], data)) {
        g_test_skip("no such renderer on this host");
        machine_exit(&m[0]);
        machine_exit(&m[1]);
        return;
    }
    for (unsigned i = 0; i < n && !g_test_failed(); i++) {
        unsigned ntex = rnd(4), units = 0;
        float z = g_test_rand_double_range(-0.9, 0.9);

        for (int k = 0; k < TEXTURES + MiB; k += 4) {
            stl_he_p(m[0].vram + k, g_test_rand_int());
        }
        memcpy(m[1].vram, m[0].vram, TEXTURES + MiB);
        m[0].version = m[1].version = i;
        set_defaults(&m[0]);
        set_defaults(&m[1]);
        random_target(m);
        if (COLORPITCH_FORMAT(r300_reg(&m[0].st, R_RB3D_COLORPITCH0)) ==
            CF_ARGB32323232 ||
            (r300_reg(&m[0].st, R_US_OUT_FMT_0) & 0x1f) == OF_C4_16_FP) {
            /* random bits are not good floats */
            memset(m[0].vram, 0, DEPTH);
            memset(m[1].vram, 0, DEPTH);
        }
        random_pixel_ops(m);
        for (unsigned t = 0; t < ntex; t++) {
            random_texture(m, t);
            units |= 1u << t;
        }
        reg2(m, R_TX_ENABLE, units);
        random_program(m, ntex, 1 + rnd(12));
        {
            const char *e0 = draw_quad(&m[0], z), *e1 = draw_quad(&m[1], z);

            g_assert_cmpstr(e0, ==, e1);
        }
        compare_targets(m, i);
    }
    machine_exit(&m[0]);
    machine_exit(&m[1]);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/r300/vs/math", test_vs_math);
    g_test_add_func("/r300/vs/flow", test_vs_flow);
    g_test_add_func("/r300/tex/layout", test_tex_layout);
    g_test_add_func("/r300/tex/dxt", test_tex_dxt);
    g_test_add_func("/r300/limits", test_limits);
    g_test_add_data_func("/r300/soft/draw", &r300_soft_ops, test_draw);
    g_test_add_data_func("/r300/soft/arrays", &r300_soft_ops, test_arrays);
    g_test_add_data_func("/r300/soft/depth", &r300_soft_ops, test_depth);
    g_test_add_data_func("/r300/soft/filter", &r300_soft_ops, test_filter);
    g_test_add_func("/r300/soft/clip", test_clip);
#ifdef CONFIG_DARWIN
    g_test_add_data_func("/r300/metal/draw", &r300_metal_ops, test_draw);
    g_test_add_data_func("/r300/metal/arrays", &r300_metal_ops, test_arrays);
    g_test_add_data_func("/r300/metal/depth", &r300_metal_ops, test_depth);
    g_test_add_data_func("/r300/metal/filter", &r300_metal_ops, test_filter);
    g_test_add_data_func("/r300/metal/random", &r300_metal_ops, test_random);
#endif
    return g_test_run();
}
