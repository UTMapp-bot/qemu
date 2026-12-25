/*
 * ATI R300 3D pipeline: from register state to draws for a host renderer
 *
 *   r300_draw.c   vertex fetch, vertex shading, primitive assembly,
 *                 rasterizer routing: fills an R300Draw
 *   r300_pvs.c    vertex programs: interpreter
 *   r300_us.c     fragment programs: decoder and interpreter
 *   r300_tex.c    texture layout and texel formats
 *   r300_msl.c    vertex and fragment programs as Metal shader source
 *   r300_soft.c   reference renderer on the CPU
 *   r300_metal.m  renderer on Apple GPUs
 *
 * Nothing in here knows about the PCI device. Everything that comes out of
 * the register file or guest memory is untrusted: an R300Draw is validated
 * once, in r300_draw.c, so that renderers can rely on its bounds.
 *
 * Video memory holds what the chip sees, that is little-endian data. The byte
 * swappers of a big-endian machine sit at the aperture and at the bus
 * interface, which belong to the device.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_DISPLAY_R300_H
#define HW_DISPLAY_R300_H

#include <math.h>
#include "qapi/error.h"
#include "r300_regs.h"

#define R300_REG_SPACE      0x5000
#define R300_PVS_CODE       0       /* vectors in the vertex engine's memory */
#define R300_PVS_CONST      512
#define R300_PVS_UCP        1024    /* user clip planes */
#define R300_PVS_VECS       1040
#define R300_PVS_INSTS      256
#define R300_PVS_CONSTS     256
#define R300_PVS_INPUTS     16
#define R300_PVS_OUTPUTS    16
#define R300_NUM_TEX        16
#define R300_NUM_TARGETS    4
#define R300_NUM_TEMPS      32
#define R300_NUM_CONSTS     32
#define R300_MAX_ALU        64
#define R300_MAX_TEX_INST   32
#define R300_MAX_LEVELS     12      /* 2048 .. 1 */
#define R300_MAX_VARYINGS   12
#define R300_MAX_DIM        4096    /* render target coordinates */

typedef struct R300State {
    uint32_t regs[R300_REG_SPACE / 4];
    uint32_t pvs[R300_PVS_VECS][4];
    uint32_t pvs_addr;              /* next vector to upload */
    uint32_t pvs_comp;
} R300State;

static inline uint32_t r300_reg(const R300State *st, uint32_t addr)
{
    return st->regs[addr / 4];
}

static inline float r300_regf(const R300State *st, uint32_t addr)
{
    union { uint32_t u; float f; } v = { .u = r300_reg(st, addr) };
    return v.f;
}

/* A write to a 3D register, from the command stream or the CPU. */
void r300_state_write(R300State *st, uint32_t addr, uint32_t val);

/* The chip's byte swap codes: none, 16-bit, 32-bit, half-dword. */
static inline uint32_t r300_swap32(uint32_t v, unsigned mode)
{
    switch (mode & 3) {
    case 1:
        return ((v & 0x00ff00ffu) << 8) | ((v >> 8) & 0x00ff00ffu);
    case 2:
        return bswap32(v);
    case 3:
        return (v << 16) | (v >> 16);
    default:
        return v;
    }
}

/* ---- vertex programs ---- */

typedef struct R300VsProgram {
    const uint32_t (*code)[4];      /* R300_PVS_INSTS instructions */
    const float (*consts)[4];       /* R300_PVS_CONSTS vectors */
    unsigned first, last;           /* inclusive */
    uint32_t fc_opc;                /* 16 flow control instructions */
    uint32_t fc_addrs[16], fc_loop[16];
} R300VsProgram;

/*
 * Run the program for one vertex. *budget is a number of instructions, shared
 * by all vertices of a draw, that keeps a program full of loops from running
 * for minutes; the program is cut short when it runs out.
 */
void r300_vs_run(const R300VsProgram *p, const float in[R300_PVS_INPUTS][4],
                 float out[R300_PVS_OUTPUTS][4], uint64_t *budget);
/*
 * True without flow control and most relative addressing, which are left to
 * r300_vs_run().
 */
bool r300_vs_is_simple(const R300VsProgram *p);

/* ---- fragment programs ---- */

/*
 * How a render target is stored; the comment names the channels per texel,
 * from the least significant bit up (C0 to C3 as US_OUT_FMT selects them).
 */
typedef enum R300CbView {
    CBV_NONE,
    CBV_8888,           /* C0 C1 C2 C3 */
    CBV_565,            /* C0 C1 C2 */
    CBV_1555,           /* C0 C1 C2 C3 */
    CBV_4444,           /* C0 C1 C2 C3 */
    CBV_I8,             /* C2 */
    CBV_UV88,           /* C2 C0 */
    CBV_16,             /* C0 */
    CBV_16_16,          /* C0 C1 */
    CBV_16_16_16_16,    /* C0 C1 C2 C3 */
    CBV_16F,
    CBV_16F_16F,
    CBV_16F_16F_16F_16F,
    CBV_32F,
    CBV_32F_32F,
    CBV_32F_32F_32F_32F,
    CBV__MAX
} R300CbView;

unsigned r300_cb_bpp(R300CbView v);
/* The same for the format of RB3D_COLORPITCH; 0 if there is no such format. */
unsigned r300_cb_format_bpp(uint32_t colorpitch);
bool r300_cb_is_float(R300CbView v);
/*
 * Two channels of 16 or 32 bits are not enabled by the bits of the channel
 * mask that belong to where they are kept, but by those of C2 and C0.
 */
static inline uint32_t r300_cb_mask(R300CbView v, uint32_t mask)
{
    switch (v) {
    case CBV_16_16:
    case CBV_16F_16F:
        return (mask >> 2 & 1) | (mask & 1) << 1;
    case CBV_32F_32F:
        return (mask >> 2 & 1) | (mask & 1) << 2;
    default:
        return mask;
    }
}

/* 0 times anything is 0, infinity and NaN included, as in Direct3D 9. */
static inline float r300_mul(float a, float b)
{
    return a == 0.0f || b == 0.0f ? 0.0f : a * b;
}

/* 1.5.10 floats */
static inline float r300_half(uint32_t h)
{
    unsigned e = (h >> 10) & 0x1f, m = h & 0x3ff;
    float f = !e ? ldexpf(m, -24) : e == 31 ? (m ? NAN : INFINITY) :
              ldexpf(1.0f + m / 1024.0f, (int)e - 15);

    return h & 0x8000 ? -f : f;
}

#define R300_DIM_NONE       0xff    /* nothing bound: reads (0, 0, 0, 1) */

/* what a texture fetch needs to know at compile time */
typedef struct R300FsUnit {
    uint8_t dim;                    /* TXF1_COORD_TYPE, or R300_DIM_NONE */
    uint8_t swizzle[4];             /* R, G, B, A <- X, Y, Z, W, 0, 1 */
    /*
     * bits 2:0: S, T, R see the border, 5:3: after mirroring once,
     * 6: with a linear filter
     */
    uint8_t border;
    uint8_t clamp;                  /* bits 2:0: S, T, R clamp to 0 to 1 */
} R300FsUnit;

/*
 * A fragment program with everything that shapes the code generated for it;
 * the rest of the state is uniforms. No padding may hold garbage: renderers
 * compare and hash the bytes.
 */
typedef struct R300FsKey {
    uint32_t alu[R300_MAX_ALU][4];  /* RGB_ADDR, ALPHA_ADDR, RGB_INST, ALPHA */
    uint32_t tex[R300_MAX_TEX_INST];
    uint8_t node_tex[4], node_alu[4];
    uint8_t num_nodes, num_tex, num_alu;
    uint8_t num_varyings;
    int8_t route[R300_NUM_TEMPS];   /* varying a temporary starts with, or -1 */
    R300FsUnit unit[R300_NUM_TEX];
    uint16_t units;                 /* units the program samples */
    uint8_t num_targets;
    uint8_t target_view[R300_NUM_TARGETS];
    int8_t target_src[R300_NUM_TARGETS]; /* program output, or -1 */
    uint8_t depth_bpp;              /* 0: no depth/stencil test */
    uint8_t writes_depth;
    uint8_t clip_planes;            /* mask of user clip planes */
} R300FsKey;

/* Uniforms; the layout is shared with the generated Metal code. */
typedef struct R300FsUniforms {
    float consts[R300_NUM_CONSTS][4];
    float blend_color[4];           /* in the order of C0 to C3 */
    float fog_color[4];             /* w: constant fog factor */
    float border[R300_NUM_TEX][4];
    float tex_size[R300_NUM_TEX][4]; /* w, h, d, LOD bias */
    float poly_offset[4];           /* front scale, offset, back */
    int32_t cliprect[4][4];         /* x0, y0, x1, y1, inclusive */
    uint32_t out_sel[R300_NUM_TARGETS][4]; /* Cn <- A, R, G, B */
    uint32_t cblend, ablend, chanmask, rop;
    uint32_t alpha_func, clip_rule, fog_blend, depth_src;
    uint32_t zcntl, zscntl, zrefmask, flags;
    uint32_t zclear, pad[3];        /* depth buffer word for U_ZCLEAR */
} R300FsUniforms;

#define R300_U_POLY_FRONT   (1u << 0)   /* as in SU_POLY_OFFSET_ENABLE */
#define R300_U_POLY_BACK    (1u << 1)
#define R300_U_ZCLEAR       (1u << 2)   /* depth is cleared, not tested */
#define R300_U_COUNT        (1u << 3)   /* count samples that pass */

/*
 * Decode the program and routing in st. Returns NULL, or why the program
 * cannot run. Targets, units and depth are filled in by r300_draw.c.
 */
const char *r300_fs_decode(const R300State *st, R300FsKey *key,
                           uint32_t *targets_written);

/*
 * Texture lookup for the four pixels of a quad (left to right, top to
 * bottom); the result is in the order of the texel's X, Y, Z, W.
 */
typedef void (*R300SampleFn)(void *opaque, unsigned unit,
                             const float coord[4][4], const float lod_bias[4],
                             float out[4][4]);

typedef struct R300FsResult {
    float color[R300_NUM_TARGETS][4];   /* RGBA */
    float depth;
    bool kill;
} R300FsResult;

/* Run the program for a quad of pixels. */
void r300_fs_run(const R300FsKey *key, const float consts[][4],
                 const float varyings[4][R300_MAX_VARYINGS][4],
                 const float depth[4], R300SampleFn sample, void *opaque,
                 R300FsResult res[4]);

/* ---- textures ---- */

typedef struct R300Texture {
    bool bound;
    uint8_t format;                 /* TXF_* */
    uint8_t dim;                    /* 0 2D, 1 3D, 2 cube */
    uint8_t levels;
    uint8_t is_signed;              /* bit 0 X .. bit 3 W */
    bool gamma, yuv;
    uint8_t wrap[3];
    uint8_t mag, min, mip;          /* TX_FILTER0 codes */
    uint8_t max_level;              /* most detailed level that is used */
    uint8_t aniso;                  /* log2 */
    float border[4];                /* X, Y, Z, W */
    float lod_bias;
    uint32_t width, height, depth;
    uint32_t addr;                  /* card address */
    uint32_t vram_off;              /* offset in VRAM, if data is NULL */
    const uint8_t *data;            /* texels staged from bus memory */
    void *stage;                    /* renderer's handle for data */
    uint64_t version;               /* changes with the contents in VRAM */
    uint32_t size;                  /* bytes, all levels */
    uint32_t level_off[R300_MAX_LEVELS];
    uint32_t level_pitch[R300_MAX_LEVELS];  /* bytes per row (of blocks) */
    uint32_t level_slice[R300_MAX_LEVELS];  /* bytes per face or slice */
} R300Texture;

/* Decode unit's registers. False if the format is not supported. */
bool r300_tex_setup(const R300State *st, unsigned unit, R300Texture *t);
/* bytes per texel, or per 4x4 block when *block */
unsigned r300_tex_bpp(unsigned format, bool *block);
static inline uint32_t r300_minify(uint32_t v, unsigned level)
{
    return MAX(v >> level, 1);
}
static inline uint32_t r300_tex_slices(const R300Texture *t, unsigned level)
{
    return t->dim == 1 ? r300_minify(t->depth, level) : t->dim == 2 ? 6 : 1;
}
/*
 * One row of texels of a face or slice, as X, Y, Z, W. src is the first byte
 * of the face; w texels are written.
 */
void r300_tex_decode_row(const R300Texture *t, const uint8_t *src,
                         unsigned level, uint32_t y, uint32_t w,
                         float (*out)[4]);
/*
 * The interpreter's sampler, for the four pixels of a quad. base is the first
 * byte of the texture; coordinates are s, t, r and lod_bias a bias on top of
 * the texture's own.
 */
void r300_tex_sample(const R300Texture *t, const uint8_t *base,
                     const float coord[4][4], const float lod_bias[4],
                     float out[4][4]);

/* ---- draws ---- */

typedef struct R300Target {
    uint32_t vram_off;
    uint32_t pitch;                 /* bytes */
    R300CbView view;
} R300Target;

typedef enum R300Topology { R300_TRIANGLES, R300_LINES } R300Topology;

/* Vertex shading on the host GPU: see r300_msl.c. */
typedef struct R300VsKey {
    uint32_t code[R300_PVS_INSTS][4];
    uint16_t num_insts;
    uint16_t inputs;                /* mask of input vectors read */
    uint8_t num_varyings;
    uint8_t clip_planes;
    uint8_t persp;                  /* the VTE divides by w */
    uint8_t fog_src;                /* output component; 0xff none, 0xfe z */
    uint8_t pos_out;
    /* output << 2 | component, or 0x80 for 0.0, 0x81 for 1.0 */
    uint8_t vary[R300_MAX_VARYINGS][4];
} R300VsKey;

typedef struct R300VsUniforms {
    float consts[R300_PVS_CONSTS][4];
    float ucp[6][4];
    float vport[8];                 /* xs, xo, ys, yo, zs, zo */
    float fog[4];                   /* scale, offset */
} R300VsUniforms;

/*
 * One draw. Vertices are vectors of four floats, stride vectors per vertex:
 * clip space position (window x = (x / w + 1) * R300_MAX_DIM / 2, y likewise
 * downwards), {fog, 0, 0, 0}, the varyings, and with user clip planes two
 * vectors of distances. With vs set they are the program's inputs instead.
 */
typedef struct R300Draw {
    R300FsKey fs;
    R300FsUniforms u;
    R300Texture tex[R300_NUM_TEX];
    R300Target target[R300_NUM_TARGETS];
    R300Target depth;               /* view is unused */
    uint32_t scissor[4];            /* x0, y0, x1, y1, exclusive */
    uint32_t cull;                  /* SU_CULL_MODE */

    R300VsKey *vs;                  /* owned */
    R300VsUniforms *vsu;            /* owned */
    float (*verts)[4];              /* owned */
    uint32_t stride, num_verts;
    uint32_t *indices;              /* owned */
    uint32_t num_tri_indices;       /* triangles come first */
    uint32_t num_line_indices;
} R300Draw;

typedef struct R300DrawEnv {
    void *opaque;
    /* card addresses; false if [addr, addr + len) is not all mapped */
    bool (*read)(void *opaque, uint32_t addr, void *dst, uint32_t len);
    /*
     * Offset of a card address in VRAM and the bytes that follow it there;
     * false if the address is elsewhere. For render targets the offset may
     * be in memory behind VRAM that the renderer can use as well.
     */
    bool (*target_to_vram)(void *opaque, uint32_t addr, uint32_t *off,
                           uint32_t *avail);
    bool (*to_vram)(void *opaque, uint32_t addr, uint32_t *off,
                    uint32_t *avail);
    bool gpu_vertex_shading;
} R300DrawEnv;

/*
 * Build a draw from the state. vf is VAP_VF_CNTL; data the dwords after it in
 * the packet, or the index buffer. Returns NULL and fills d, which the caller
 * frees with r300_draw_clear(), or says why there is nothing to draw.
 * Textures outside of VRAM are left to the caller: vram_off is ~0.
 */
const char *r300_draw_build(const R300State *st, const R300DrawEnv *env,
                            uint32_t vf, const uint32_t *data, uint32_t ndata,
                            R300Draw *d);
void r300_draw_clear(R300Draw *d);

/* ---- renderers ---- */

typedef struct R300Renderer R300Renderer;

typedef struct R300RendererOps {
    const char *name;
    bool gpu_vertex_shading;
    /* vram is page aligned and stays mapped until destroy */
    R300Renderer *(*create)(uint8_t *vram, size_t size, Error **errp);
    void (*destroy)(R300Renderer *r);
    /*
     * Memory for texels from the bus, valid for the next draw. Without a
     * draw, finish() frees it.
     */
    uint8_t *(*stage)(R300Renderer *r, size_t len, void **handle);
    /*
     * May return before the draw is done; VRAM then changes behind the back
     * of the caller until finish() returns.
     */
    void (*draw)(R300Renderer *r, const R300Draw *d);
    void (*finish)(R300Renderer *r);
    /* Samples that passed the depth test; call finish() first. */
    uint32_t (*zpass)(R300Renderer *r, uint32_t reset_to);
    /*
     * A texture of the display's device that shows VRAM, or NULL. Called by
     * the main thread.
     */
    void *(*scanout_texture)(R300Renderer *r, void *device, uint32_t off,
                             uint32_t pitch, uint32_t width, uint32_t height);
} R300RendererOps;

extern const R300RendererOps r300_soft_ops;
#ifdef CONFIG_DARWIN
extern const R300RendererOps r300_metal_ops;
#endif

/* ---- Metal shader source ---- */

/*
 * A library with a fragment function "f" for the program, and a vertex
 * function "v" that passes on vertices that have been shaded already.
 * early_z: test the depth first; needs quad-scoped operations.
 */
char *r300_msl_fragment(const R300FsKey *key, bool early_z);
/* A library with a vertex function "v" that runs the vertex program. */
char *r300_msl_vertex(const R300VsKey *key);

#endif
