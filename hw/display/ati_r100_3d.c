/*
 * QEMU ATI Radeon R100 emulation: 3D engine
 *
 * Copyright (c) 2026 RetroBoot contributors
 * Copyright (c) 2026 Bruno Castelló
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Decodes the draw packets, and the registers for them, into commands for the
 * renderer. The registers are those of AMD's documentation and of the radeon
 * drivers of Linux, X.org and Mesa.
 *
 * Buffers: the renderer has the contents of a colour buffer from the first draw
 * on. They are copied back to memory when the guest could look at it: when it
 * waits for the engine to be idle or for an interrupt from the command stream,
 * when the 2D engine or a texture uses the same memory, and for the display.
 * Real hardware does not promise more. Depth buffers stay in the renderer.
 */

#include "qemu/osdep.h"
#include <math.h>
#include "qemu/cutils.h"
#include "qemu/log.h"
#include "qemu/main-loop.h"
#include "qapi/error.h"
#include "hw/core/boards.h"
#include "hw/core/cpu.h"
#include "system/memory.h"
#include "system/physmem.h"
#include "system/tcg.h"
#include "ati_r100.h"
#include "ati_regs.h"
#include "trace.h"

#define PP_MISC                     0x1c14
#define PP_FOG_COLOR                0x1c18
#define RE_SOLID_COLOR              0x1c1c
#define RB3D_BLENDCNTL              0x1c20
#define RB3D_DEPTHOFFSET            0x1c24
#define RB3D_ZSTENCILCNTL           0x1c2c
#define RB3D_DEPTHCLEARVALUE        0x1c30
#define PP_CNTL                     0x1c38
#define RB3D_CNTL                   0x1c3c
#define RB3D_COLOROFFSET            0x1c40
#define RE_WIDTH_HEIGHT             0x1c44
#define RB3D_COLORPITCH             0x1c48
#define SE_CNTL                     0x1c4c
#define SE_COORD_FMT                0x1c50
#define PP_TXFILTER_0               0x1c54
#define PP_TXFORMAT_0               0x1c58
#define PP_TXOFFSET_0               0x1c5c
#define PP_TXCBLEND_0               0x1c60
#define PP_TXABLEND_0               0x1c64
#define PP_TFACTOR_0                0x1c68
#define PP_TX_STRIDE                0x18
#define PP_TEX_SIZE_0               0x1d04
#define PP_TEX_PITCH_0              0x1d08
#define PP_TEX_SIZE_STRIDE          0x08
#define RB3D_STENCILREFMASK         0x1d7c
#define RB3D_ROPCNTL                0x1d80
#define SE_VPORT_XSCALE             0x1d98
#define SE_VPORT_XOFFSET            0x1d9c
#define SE_VPORT_YSCALE             0x1da0
#define SE_VPORT_YOFFSET            0x1da4
#define SE_VPORT_ZSCALE             0x1da8
#define SE_VPORT_ZOFFSET            0x1dac
#define SE_ZBIAS_FACTOR             0x1db0
#define SE_ZBIAS_CONSTANT           0x1db4
#define SE_CNTL_STATUS              0x2140
#define SE_TCL_VECTOR_INDX_REG      0x2200
#define SE_TCL_VECTOR_DATA_REG      0x2204
#define SE_TCL_SCALAR_INDX_REG      0x2208
#define SE_TCL_SCALAR_DATA_REG      0x220c
#define SE_TCL_MATERIAL_EMISSIVE    0x2210
#define SE_TCL_MATERIAL_AMBIENT     0x2220
#define SE_TCL_MATERIAL_DIFFUSE     0x2230
#define SE_TCL_MATERIAL_SPECULAR    0x2240
#define SE_TCL_SHININESS            0x2250
#define SE_TCL_OUTPUT_VTX_SEL       0x2258
#define SE_TCL_MATRIX_SELECT_0      0x225c
#define SE_TCL_MATRIX_SELECT_1      0x2260
#define SE_TCL_UCP_VERT_BLEND_CTL   0x2264
#define SE_TCL_TEXTURE_PROC_CTL     0x2268
#define SE_TCL_LIGHT_MODEL_CTL      0x226c
#define SE_TCL_PER_LIGHT_CTL_0      0x2270
#define RE_TOP_LEFT                 0x26c0

/* RB3D_CNTL */
#define RB3D_PLANE_MASK_ENABLE      BIT(1)
#define RB3D_Z_ENABLE               BIT(8)
/* PP_CNTL */
#define PP_TEX_0_ENABLE             BIT(4)
/* SE_CNTL */
#define SE_VPORT_XY_XFORM_ENABLE    BIT(24)
#define SE_VPORT_Z_XFORM_ENABLE     BIT(25)
/* SE_COORD_FMT */
#define SE_VTX_XY_PRE_MULT          BIT(0)
#define SE_VTX_Z_PRE_MULT           BIT(1)
/* the texture coordinates count texels, and do not go from 0 to 1 */
#define SE_VTX_ST_NONPARAMETRIC(unit) BIT(8 + (unit))
#define SE_VTX_W0_IS_NOT_1_OVER_W0  BIT(16)
#define SE_VTX_ST_PRE_MULT(unit)    BIT(17 + 2 * (unit))
/* SE_CNTL_STATUS */
#define SE_VC_SWAP                  3
#define SE_TCL_BYPASS               BIT(8)
/* PP_TXFORMAT */
#define TXFORMAT_NON_POWER2         BIT(7)

/* The vertex format of a draw packet, in the order of the data */
#define VTX_W0                      BIT(0)
#define VTX_FPCOLOR                 BIT(1)
#define VTX_FPALPHA                 BIT(2)
#define VTX_PKCOLOR                 BIT(3)
#define VTX_FPSPEC                  BIT(4)
#define VTX_FPFOG                   BIT(5)
#define VTX_PKSPEC                  BIT(6)
#define VTX_N0                      BIT(18)
#define VTX_Z0                      BIT(31)
#define VTX_MAX_DWORDS              32

static const struct {
    uint32_t st, q;
} vtx_tex[] = {
    { BIT(7), BIT(14) }, { BIT(8), BIT(9) },
    { BIT(10), BIT(11) }, { BIT(12), BIT(13) },
};

/* The control word of a primitive */
#define VF_PRIM_TYPE                0xf
#define VF_WALK                     0x30
#define VF_WALK_INDICES             0x10
#define VF_COLOR_ORDER_RGBA         BIT(6)
#define VF_TCL_ENABLE               BIT(9)

/* Vector memory of the TCL unit, in units of 4 dwords */
#define TCL_VECTORS                 256
#define TCL_SCALARS                 512
#define TCL_VS_LIGHT_AMBIENT        64
#define TCL_VS_LIGHT_DIFFUSE        72
#define TCL_VS_LIGHT_SPECULAR       80
#define TCL_VS_LIGHT_POSITION       88
#define TCL_VS_LIGHT_SPOT           96
#define TCL_VS_LIGHT_ATTENUATION    104
#define TCL_VS_EYE2CLIP             112
#define TCL_VS_CLIP_PLANE           116
#define TCL_VS_GLOBAL_AMBIENT       122
#define TCL_VS_FOG                  123
#define TCL_VS_EYE                  124
/* and its scalar memory */
#define TCL_SS_SPOT_EXPONENT        8
#define TCL_SS_SPOT_CUTOFF          16
#define TCL_SS_1_OVER_CONSTANT      40

/* What the TCL unit does with the vertices of a draw */
typedef struct TCLLight {
    uint32_t control;
    float ambient[4], diffuse[4], specular[4];
    float position[4], spot[4], attenuation[4];
    float exponent, cutoff, inv_constant;
} TCLLight;

typedef struct TCLState {
    bool enabled;
    float mvp[4][4];
    float modelview[4][4];
    float normal[4][4];         /* inverse transpose of modelview */

    uint32_t output_sel;
    uint32_t texture_proc;
    bool generates_tex;
    float tex_matrix[ATI_3D_UNITS][4][4];

    uint32_t light_model;
    float emissive[4], ambient[4], diffuse[4], specular[4], shininess;
    float global_ambient[4];
    float eye[4];
    int lights;
    TCLLight light[8];

    uint32_t clip_control;
    unsigned int clip_planes;
    float clip_plane[ATI_3D_CLIP_PLANES][4];
    unsigned int fog_mode;
    float fog[4];
} TCLState;

/* A colour buffer that the renderer has */
typedef struct ATITarget {
    ATIImage image;             /* width is 0 if this is not used */
    bool drawn;                 /* and not copied to memory yet */
    bool valid;                 /* the same as in memory if VRAM is not newer */
    unsigned int first_row, last_row;   /* changed since the last copy */
    uint64_t age;               /* of the VRAM it was the same as */
    uint64_t last_use;
    ATIFrame *frame;
} ATITarget;

typedef struct ATITextureEntry {
    uint32_t addr;
    ATITexture info;            /* len is 0 if this is not used */
    uint64_t age;               /* in VRAM */
    uint64_t hash;              /* anywhere else */
} ATITextureEntry;

struct ATI3DState {
    ATIRenderer *renderer;
    bool waiting;

    ATITarget target[ATI_3D_TARGETS];
    uint64_t use_count;

    ATITextureEntry *textures;
    uint64_t texture_bytes;

    /*
     * Which pages of the VRAM have been written, and when. This comes from the
     * dirty bits for the display, which get lost when they are read. So they
     * are collected here, and set again for the display when it needs them.
     */
    uint64_t *page_age;
    bool *page_is_dirty;
    uint64_t age;

    /* 3D_LOAD_VBPNTR */
    unsigned int arrays;
    struct ATIVertexArray {
        uint32_t addr;
        unsigned int count, stride;     /* dwords */
    } array[16];

    uint32_t tcl_vector[TCL_VECTORS * 4];
    uint32_t tcl_scalar[TCL_SCALARS];
    unsigned int vector_index, vector_stride, vector_dword;
    unsigned int scalar_index, scalar_stride;
    TCLState tcl;
};

/* All textures are dropped when there are more than this */
#define TEXTURE_BYTES_MAX (256 * MiB)

static uint32_t reg(ATIVGAState *s, uint32_t addr)
{
    return s->r100->regs[addr / 4];
}

static float to_float(uint32_t value)
{
    union {
        uint32_t u;
        float f;
    } v = { .u = value };

    return v.f;
}

static float reg_float(ATIVGAState *s, uint32_t addr)
{
    return to_float(reg(s, addr));
}

static void unpack_argb(uint32_t color, float *rgba)
{
    rgba[0] = extract32(color, 16, 8) / 255.0f;
    rgba[1] = extract32(color, 8, 8) / 255.0f;
    rgba[2] = extract32(color, 0, 8) / 255.0f;
    rgba[3] = extract32(color, 24, 8) / 255.0f;
}

/*
 * A byte swap as what to XOR the offset of a byte with: 1 swaps bytes and 2
 * swaps halves. Two of them after each other are the XOR of both.
 */
static uint8_t swap_to_xor(unsigned int mode)
{
    mode &= 3;
    return mode ^ (mode >> 1);
}

/*
 * What the engines see in the VRAM went through the swap of the aperture that
 * the CPU has written it to, for elements of the size of a pixel. Data in
 * system memory did not.
 */
static uint8_t memory_swap(ATIVGAState *s, uint32_t addr, unsigned int bpp)
{
    uint64_t offset;
    unsigned int mode;

    if (!ati_mem_vram(s, addr, 1, &offset)) {
        return 0;
    }
    mode = ati_r100_cpu_swap(s, offset);
    if (mode && bpp == 4) {
        mode = 2;
    } else if (mode && bpp == 2) {
        mode = 1;
    }
    return swap_to_xor(mode);
}

/*
 * Writes to VRAM
 */

static void collect_writes(ATIVGAState *s, uint64_t offset, uint64_t len)
{
    ATI3DState *e3d = s->r100->e3d;
    ram_addr_t ram = memory_region_get_ram_addr(&s->vga.vram);
    uint64_t end = DIV_ROUND_UP(MIN(offset + len, s->vga.vram_size), 4096);
    bool any = false;

    for (uint64_t i = offset / 4096; i < end; i++) {
        if (!physical_memory_get_dirty_flag(ram + i * 4096, DIRTY_MEMORY_VGA)) {
            continue;
        }
        if (!any) {
            e3d->age++;
            any = true;
        }
        e3d->page_age[i] = e3d->age;
        e3d->page_is_dirty[i] = true;
        physical_memory_test_and_clear_dirty(ram + i * 4096, 4096,
                                             DIRTY_MEMORY_VGA, NULL);
    }
}

/* When was this written last? */
static uint64_t vram_age(ATIVGAState *s, uint64_t offset, uint64_t len)
{
    ATI3DState *e3d = s->r100->e3d;
    uint64_t age = 0;

    if (!tcg_enabled()) {
        /* Other accelerators do not set the dirty bits right away */
        return ++e3d->age;
    }
    collect_writes(s, offset, len);
    for (uint64_t i = offset / 4096; i <= (offset + len - 1) / 4096; i++) {
        age = MAX(age, e3d->page_age[i]);
    }
    return age;
}

/*
 * The display does not only clear the dirty bits of what it shows, but those of
 * whole units of 64 pages.
 */
#define DISPLAY_UNIT (64 * 4096)

void ati_3d_before_display(ATIVGAState *s)
{
    ATI3DState *e3d = s->r100->e3d;
    ram_addr_t ram = memory_region_get_ram_addr(&s->vga.vram);
    uint64_t offset, len, start;

    ati_r100_front(s, &offset, &len);
    if (!e3d || !len) {
        return;
    }
    start = MAX(QEMU_ALIGN_DOWN(ram + offset, DISPLAY_UNIT), ram) - ram;
    collect_writes(s, start,
                   ROUND_UP(ram + offset + len, DISPLAY_UNIT) - ram - start);

    len = MIN(len, s->vga.vram_size - MIN(offset, s->vga.vram_size));
    for (uint64_t i = offset / 4096; i * 4096 < offset + len; i++) {
        if (e3d->page_is_dirty[i]) {
            e3d->page_is_dirty[i] = false;
            memory_region_set_dirty(&s->vga.vram, i * 4096, 4096);
        }
    }
}

void ati_3d_after_display(ATIVGAState *s)
{
    ram_addr_t ram = memory_region_get_ram_addr(&s->vga.vram);
    uint64_t offset, len, start, end;

    ati_r100_front(s, &offset, &len);
    if (!s->r100->e3d || !len) {
        return;
    }
    /* A vCPU could have written to the rest of these units in the meantime */
    start = MAX(QEMU_ALIGN_DOWN(ram + offset, DISPLAY_UNIT), ram) - ram;
    end = ROUND_UP(ram + offset + len, DISPLAY_UNIT) - ram;
    offset = MIN(offset, s->vga.vram_size);
    len = MIN(len, s->vga.vram_size - offset);
    end = MIN(end, s->vga.vram_size);
    if (start < offset) {
        memory_region_set_dirty(&s->vga.vram, start, offset - start);
    }
    if (offset + len < end) {
        memory_region_set_dirty(&s->vga.vram, offset + len,
                                end - offset - len);
    }
}

/*
 * Buffers
 */

bool ati_3d_busy(ATIVGAState *s)
{
    return s->r100->e3d && s->r100->e3d->waiting;
}

/* Is there nothing left that a wait for the renderer could take long for? */
bool ati_3d_idle(ATIVGAState *s)
{
    return !s->r100->e3d || ati_gl_is_idle(s->r100->e3d->renderer);
}

/*
 * Wait for the renderer. This can take as long as drawing a frame, and there
 * is sound to play in the meantime. So the vCPU releases the BQL for it. That
 * is only possible if there is no other vCPU which could use the device.
 */
static void wait_for_renderer(ATIVGAState *s, ATIFrame *frame)
{
    ATI3DState *e3d = s->r100->e3d;
    bool unlock = current_cpu && bql_locked() &&
                  current_machine->smp.max_cpus == 1;

    if (!ati_gl_must_wait(e3d->renderer, frame)) {
        return;
    }
    if (unlock) {
        e3d->waiting = true;
        bql_unlock();
    }
    ati_gl_wait(e3d->renderer, frame);
    if (unlock) {
        bql_lock();
        e3d->waiting = false;
    }
}

static uint64_t target_len(const ATITarget *t)
{
    return (uint64_t)t->image.pitch * t->image.height;
}

static int target_index(ATI3DState *e3d, const ATITarget *t)
{
    return t - e3d->target;
}

static bool overlaps(uint64_t a, uint64_t a_len, uint64_t b, uint64_t b_len)
{
    return a < b + b_len && b < a + a_len;
}

/* Is a part of the target at this place in the VRAM? */
static bool target_in_vram(ATIVGAState *s, const ATITarget *t, uint64_t offset,
                           uint64_t len)
{
    uint64_t start;

    return t->image.width &&
           ati_mem_vram(s, t->image.addr, 1, &start) &&
           overlaps(start, target_len(t), offset, len);
}

/* Start to copy a target to memory */
static void target_read(ATIVGAState *s, ATITarget *t)
{
    ATI3DState *e3d = s->r100->e3d;

    if (t->frame || !t->drawn) {
        return;
    }
    trace_ati_r100_read(t->image.addr, t->first_row, t->last_row);
    t->frame = ati_gl_read(e3d->renderer, target_index(e3d, t), &t->image,
                           t->first_row, t->last_row - t->first_row + 1);
    t->drawn = false;
}

static void target_land(ATIVGAState *s, ATITarget *t)
{
    ATIFrame *frame = t->frame;
    uint32_t addr;
    uint64_t offset;

    if (!frame || ati_gl_must_wait(s->r100->e3d->renderer, frame)) {
        return;
    }
    /* The address can be that of another device, which can reset this one */
    t->frame = NULL;
    addr = t->image.addr + frame->row * t->image.pitch;
    ati_mem_write(s, addr, frame->data, frame->len);
    if (ati_mem_vram(s, t->image.addr, target_len(t), &offset)) {
        t->age = vram_age(s, offset, target_len(t));
        t->valid = true;
    }
    ati_gl_free_frame(frame);
}

/* Copy a target to memory and wait for it */
static void target_sync(ATIVGAState *s, ATITarget *t)
{
    while (t->frame || t->drawn) {
        target_read(s, t);
        wait_for_renderer(s, t->frame);
        target_land(s, t);
    }
}

void ati_3d_read_frames(ATIVGAState *s)
{
    ATI3DState *e3d = s->r100->e3d;

    for (int i = 0; e3d && i < ATI_3D_TARGETS; i++) {
        target_read(s, &e3d->target[i]);
    }
}

void ati_3d_land(ATIVGAState *s)
{
    ATI3DState *e3d = s->r100->e3d;

    for (int i = 0; e3d && i < ATI_3D_TARGETS; i++) {
        target_land(s, &e3d->target[i]);
    }
}

void ati_3d_wait_frames(ATIVGAState *s)
{
    ATI3DState *e3d = s->r100->e3d;

    for (int i = 0; e3d && i < ATI_3D_TARGETS; i++) {
        if (e3d->target[i].frame) {
            wait_for_renderer(s, e3d->target[i].frame);
            target_land(s, &e3d->target[i]);
        }
    }
}

void ati_3d_sync(ATIVGAState *s)
{
    ATI3DState *e3d = s->r100->e3d;

    /*
     * Frames on their way first, to finish a page flip: a buffer must not
     * change while the display still shows it.
     */
    ati_3d_wait_frames(s);
    ati_r100_finish_flip(s);
    ati_3d_read_frames(s);
    for (int i = 0; e3d && i < ATI_3D_TARGETS; i++) {
        target_sync(s, &e3d->target[i]);
    }
    ati_r100_finish_flip(s);
}

void ati_3d_sync_range(ATIVGAState *s, uint32_t addr, uint64_t len,
                       bool write)
{
    ATI3DState *e3d = s->r100->e3d;
    uint64_t offset, front, front_len;

    if (!e3d) {
        return;
    }
    ati_r100_front(s, &front, &front_len);
    if (write && s->r100->flip_pending &&
        ati_mem_vram(s, addr, len, &offset) &&
        overlaps(offset, len, front, front_len)) {
        ati_3d_wait_frames(s);
        ati_r100_finish_flip(s);
    }
    for (int i = 0; i < ATI_3D_TARGETS; i++) {
        ATITarget *t = &e3d->target[i];

        if (t->image.width &&
            overlaps(t->image.addr, target_len(t), addr, len)) {
            target_sync(s, t);
        }
    }
}

bool ati_3d_pending(ATIVGAState *s, uint64_t offset, uint64_t len)
{
    ATI3DState *e3d = s->r100->e3d;

    for (int i = 0; e3d && i < ATI_3D_TARGETS; i++) {
        if (e3d->target[i].frame &&
            target_in_vram(s, &e3d->target[i], offset, len)) {
            return true;
        }
    }
    return false;
}

void ati_3d_forget_targets(ATIVGAState *s)
{
    ATI3DState *e3d = s->r100->e3d;

    for (int i = 0; e3d && i < ATI_3D_TARGETS; i++) {
        ATITarget *t = &e3d->target[i];

        if (t->frame) {
            wait_for_renderer(s, t->frame);
            ati_gl_free_frame(g_steal_pointer(&t->frame));
        }
        memset(t, 0, sizeof(*t));
    }
}

static void target_changed(ATITarget *t, unsigned int first, unsigned int last)
{
    last = MIN(last, t->image.height - 1);
    first = MIN(first, last);
    if (t->drawn) {
        first = MIN(first, t->first_row);
        last = MAX(last, t->last_row);
    }
    t->first_row = first;
    t->last_row = last;
    t->drawn = true;
    t->valid = false;
}

/* Does the renderer have what is in memory, or something newer? */
static bool target_is_current(ATIVGAState *s, ATITarget *t)
{
    uint64_t offset;

    if (t->drawn || t->frame) {
        return true;
    }
    return t->valid &&
           ati_mem_vram(s, t->image.addr, target_len(t), &offset) &&
           vram_age(s, offset, target_len(t)) <= t->age;
}

/* The target for a colour buffer, with its contents */
static ATITarget *target_get(ATIVGAState *s, const ATIImage *image)
{
    ATI3DState *e3d = s->r100->e3d;
    ATITarget *found = NULL, *oldest = &e3d->target[0];
    uint64_t len = (uint64_t)image->pitch * image->height;
    uint64_t offset;
    uint8_t *data;

    for (int i = 0; i < ATI_3D_TARGETS; i++) {
        ATITarget *t = &e3d->target[i];

        if (t->image.width && t->image.addr == image->addr &&
            t->image.pitch == image->pitch &&
            t->image.format == image->format &&
            t->image.swap == image->swap) {
            found = t;
        } else if (t->image.width &&
                   overlaps(t->image.addr, target_len(t), image->addr, len)) {
            /*
             * The same memory in a different layout: there is a new buffer
             * now. The old one would only be in the way of ati_3d_fill().
             */
            target_sync(s, t);
            memset(t, 0, sizeof(*t));
        }
        if (t->last_use < oldest->last_use) {
            oldest = t;
        }
    }
    if (found && image->height <= found->image.height &&
        target_is_current(s, found)) {
        found->last_use = ++e3d->use_count;
        return found;
    }

    if (!found) {
        found = oldest;
    }
    target_sync(s, found);
    found->image = *image;
    found->last_use = ++e3d->use_count;
    found->valid = ati_mem_vram(s, image->addr, len, &offset);
    if (found->valid) {
        found->age = vram_age(s, offset, len);
    }
    data = g_malloc(len);
    ati_mem_read(s, image->addr, data, len);
    ati_gl_upload(e3d->renderer, target_index(e3d, found), image, data);
    return found;
}

static bool decode_target(ATIVGAState *s, ATIImage *image)
{
    static const uint8_t formats[16] = {
        [3] = ATI_FORMAT_ARGB1555,
        [4] = ATI_FORMAT_RGB565,
        [6] = ATI_FORMAT_ARGB8888,
        [7] = ATI_FORMAT_RGB332,
        [8] = ATI_FORMAT_Y8,
        [9] = ATI_FORMAT_Y8,    /* RGB8, which has the red channel */
        [15] = ATI_FORMAT_ARGB4444,
    };
    uint32_t pitch = reg(s, RB3D_COLORPITCH);
    unsigned int format = extract32(reg(s, RB3D_CNTL), 10, 4);
    unsigned int width = pitch & 0x1ff8;
    unsigned int bpp = ati_format_bpp(formats[format]);

    if (!bpp || !width || width > ATI_3D_MAX_SIZE) {
        qemu_log_mask(LOG_UNIMP, "ati: 3D buffer format %u, width %u\n",
                      format, width);
        return false;
    }
    image->addr = reg(s, RB3D_COLOROFFSET) & ~15U;
    image->pitch = width * bpp;
    image->width = width;
    /* There is no register for it, but nothing is drawn below this */
    image->height = extract32(reg(s, RE_WIDTH_HEIGHT), 16, 11) + 1;
    image->format = formats[format];
    image->swap = swap_to_xor(pitch >> 18) ^
                  memory_swap(s, image->addr, bpp);
    return true;
}

bool ati_3d_fill(ATIVGAState *s, uint32_t addr, unsigned int stride,
                 unsigned int bypp, unsigned int x, unsigned int y,
                 unsigned int w, unsigned int h, uint32_t pixel)
{
    ATI3DState *e3d = s->r100->e3d;
    uint64_t start = addr + (uint64_t)y * stride + (uint64_t)x * bypp;
    uint64_t len = (uint64_t)(h - 1) * stride + (uint64_t)w * bypp;
    uint64_t offset, front, front_len;
    ATITarget *found = NULL;
    unsigned int row, col;

    if (!e3d) {
        return false;
    }
    /* What is on the screen stays in VRAM */
    ati_r100_next_front(s, &front, &front_len);
    if (ati_mem_vram(s, start, len, &offset) &&
        overlaps(offset, len, front, front_len)) {
        return false;
    }
    for (int i = 0; i < ATI_3D_TARGETS; i++) {
        ATITarget *t = &e3d->target[i];

        if (t->image.width &&
            overlaps(t->image.addr, target_len(t), start, len)) {
            if (found) {
                return false;
            }
            found = t;
        }
    }
    if (!found || found->image.pitch != stride ||
        ati_format_bpp(found->image.format) != bypp ||
        start < found->image.addr ||
        start + len > found->image.addr + target_len(found)) {
        return false;
    }
    row = (start - found->image.addr) / stride;
    col = (start - found->image.addr) % stride;
    if (col % bypp || col / bypp + w > found->image.width) {
        return false;
    }
    if ((w != found->image.width || h != found->image.height) &&
        !target_is_current(s, found)) {
        return false;
    }
    ati_gl_fill(e3d->renderer, target_index(e3d, found), col / bypp, row, w, h,
                pixel);
    target_changed(found, row, row + h - 1);
    found->last_use = ++e3d->use_count;
    wait_for_renderer(s, NULL);
    return true;
}

/*
 * Textures
 */

static bool texture_layout(ATIVGAState *s, int unit, ATITexture *t)
{
    static const uint8_t formats[32] = {
        [0] = ATI_FORMAT_I8,
        [1] = ATI_FORMAT_AI88,
        [2] = ATI_FORMAT_RGB332,
        [3] = ATI_FORMAT_ARGB1555,
        [4] = ATI_FORMAT_RGB565,
        [5] = ATI_FORMAT_ARGB4444,
        [6] = ATI_FORMAT_ARGB8888,
        [7] = ATI_FORMAT_RGBA8888,
        [8] = ATI_FORMAT_Y8,
        [10] = ATI_FORMAT_VYUY,
        [11] = ATI_FORMAT_YVYU,
    };
    uint32_t format = reg(s, PP_TXFORMAT_0 + unit * PP_TX_STRIDE);
    uint32_t offset = reg(s, PP_TXOFFSET_0 + unit * PP_TX_STRIDE);
    unsigned int bpp = ati_format_bpp(formats[format & 31]);
    unsigned int width, height, levels, pitch = 0;

    if (!bpp) {
        qemu_log_mask(LOG_UNIMP, "ati: texture format %u\n", format & 31);
        return false;
    }
    if (format & TXFORMAT_NON_POWER2) {
        uint32_t size = reg(s, PP_TEX_SIZE_0 + unit * PP_TEX_SIZE_STRIDE);

        width = extract32(size, 0, 11) + 1;
        height = extract32(size, 16, 11) + 1;
        pitch = (reg(s, PP_TEX_PITCH_0 + unit * PP_TEX_SIZE_STRIDE) & 0x3fe0) +
                32;
        levels = 1;
    } else {
        width = 1U << extract32(format, 8, 4);
        height = 1U << extract32(format, 12, 4);
        levels = extract32(reg(s, PP_TXFILTER_0 + unit * PP_TX_STRIDE), 16, 4) +
                 1;
    }
    if (width > ATI_3D_MAX_SIZE || height > ATI_3D_MAX_SIZE) {
        qemu_log_mask(LOG_GUEST_ERROR, "ati: texture of %ux%u\n", width,
                      height);
        return false;
    }

    memset(t, 0, sizeof(*t));
    t->format = formats[format & 31];
    t->swap = swap_to_xor(format >> 26) ^ swap_to_xor(offset);
    if (t->format != ATI_FORMAT_VYUY && t->format != ATI_FORMAT_YVYU) {
        /* Not for video, which is a string of bytes in the order of the chip */
        t->swap ^= memory_swap(s, offset & ~31U, bpp);
    }
    trace_ati_r100_texture(offset, format, width, height, t->swap);
    while (t->levels < MIN(levels, ATI_3D_LEVELS)) {
        typeof(t->level[0]) *level = &t->level[t->levels];

        level->offset = t->len;
        level->width = MAX(width >> t->levels, 1);
        level->height = MAX(height >> t->levels, 1);
        /* The small levels show that rows are aligned to 16 bytes, not 32 */
        level->pitch = pitch ? pitch : ROUND_UP(level->width * bpp, 16);
        t->len += (level->height - 1) * level->pitch +
                  MAX(level->pitch, level->width * bpp);
        t->len = ROUND_UP(t->len, 32);
        t->host_len += level->width * level->height * 4;
        t->levels++;
        if (level->width == 1 && level->height == 1) {
            break;
        }
    }
    return true;
}

static uint64_t hash_data(const uint8_t *data, uint32_t len)
{
    uint64_t hash = 0;

    /* The length is a multiple of 32 */
    for (uint32_t i = 0; i < len; i += 8) {
        hash = (hash ^ ldq_he_p(data + i)) * 0x9e3779b97f4a7c15ULL;
        hash ^= hash >> 29;
    }
    return hash;
}

/*
 * Returns the number of the texture in the renderer, or -1. Every unit has its
 * own ones: the filter is a property of the texture in GL, and the textures of
 * a draw must not replace each other.
 */
static int texture_get(ATIVGAState *s, int unit)
{
    ATI3DState *e3d = s->r100->e3d;
    uint32_t addr = reg(s, PP_TXOFFSET_0 + unit * PP_TX_STRIDE) & ~31U;
    ATITextureEntry *entry;
    ATITexture t;
    uint64_t offset, key, age = 0, hash = 0;
    uint8_t *data = NULL;
    bool same, in_vram;

    if (!texture_layout(s, unit, &t)) {
        return -1;
    }
    key = (uint64_t)addr << 32 | (uint32_t)t.level[0].width << 20 |
          t.level[0].height << 8 | t.format << 4 | t.swap << 2 | t.levels % 4;
    entry = &e3d->textures[((key * 0x9e3779b97f4a7c15ULL) >> 54) * 4 + unit];
    QEMU_BUILD_BUG_ON(ATI_3D_TEXTURES != 4 << (64 - 54) || ATI_3D_UNITS > 4);
    same = entry->info.len && entry->addr == addr &&
           !memcmp(&entry->info, &t, sizeof(t));

    ati_3d_sync_range(s, addr, t.len, false);
    in_vram = ati_mem_vram(s, addr, t.len, &offset);
    if (in_vram) {
        age = vram_age(s, offset, t.len);
        same &= age <= entry->age;
    } else {
        /* Writes to system memory leave no trace, so read it every time */
        data = g_malloc(t.len);
        ati_mem_read(s, addr, data, t.len);
        hash = hash_data(data, t.len);
        same &= entry->hash == hash;
    }

    if (!same) {
        if (!data) {
            data = g_malloc(t.len);
            ati_mem_read(s, addr, data, t.len);
        }
        e3d->texture_bytes += t.host_len;
        e3d->texture_bytes -= entry->info.host_len;
        entry->addr = addr;
        entry->info = t;
        entry->age = age;
        entry->hash = hash;
        ati_gl_texture(e3d->renderer, entry - e3d->textures, &t,
                       g_steal_pointer(&data));
    }
    g_free(data);
    return entry - e3d->textures;
}

/*
 * Transformation, clipping and lighting
 */

static void tcl_load_vector(ATI3DState *e3d, unsigned int index, float *v)
{
    for (int i = 0; i < 4; i++) {
        v[i] = to_float(e3d->tcl_vector[index % TCL_VECTORS * 4 + i]);
    }
}

static void tcl_load_matrix(ATI3DState *e3d, unsigned int slot, float m[4][4])
{
    for (int i = 0; i < 4; i++) {
        tcl_load_vector(e3d, slot * 4 + i, m[i]);
    }
}

static void load_material(ATIVGAState *s, uint32_t addr, float *v)
{
    for (int i = 0; i < 4; i++) {
        v[i] = reg_float(s, addr + i * 4);
    }
}

static void mat_mul_vec(const float m[4][4], const float *v, float *result)
{
    for (int i = 0; i < 4; i++) {
        result[i] = m[i][0] * v[0] + m[i][1] * v[1] + m[i][2] * v[2] +
                    m[i][3] * v[3];
    }
}

static float dot3(const float *a, const float *b)
{
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

static void normalize3(float *v)
{
    float len = sqrtf(dot3(v, v));

    if (len > 1e-20f) {
        for (int i = 0; i < 3; i++) {
            v[i] /= len;
        }
    }
}

/* Also makes a NaN 0 */
static float saturate(float v)
{
    return v > 0.0f ? MIN(v, 1.0f) : 0.0f;
}

/* A field of 4 bits for each texture unit */
static unsigned int unit_field(uint32_t value, int unit)
{
    return extract32(value, 16 + 4 * unit, 4);
}

static void tcl_setup(ATIVGAState *s, uint32_t vf_cntl)
{
    ATI3DState *e3d = s->r100->e3d;
    TCLState *tcl = &e3d->tcl;
    uint32_t select0 = reg(s, SE_TCL_MATRIX_SELECT_0);
    uint32_t select1 = reg(s, SE_TCL_MATRIX_SELECT_1);
    unsigned int mvp = (select1 & 15) * 4;

    memset(tcl, 0, sizeof(*tcl));
    if ((reg(s, SE_CNTL_STATUS) & SE_TCL_BYPASS) ||
        !(vf_cntl & VF_TCL_ENABLE)) {
        return;
    }
    tcl->enabled = true;

    tcl_load_matrix(e3d, select0 & 15, tcl->modelview);
    tcl_load_matrix(e3d, extract32(select0, 16, 4), tcl->normal);
    if (!buffer_is_zero(&e3d->tcl_vector[mvp * 4], 64)) {
        tcl_load_matrix(e3d, select1 & 15, tcl->mvp);
    } else {
        /* The guest has only set the two matrices that it is made of */
        float projection[4][4];

        tcl_load_matrix(e3d, TCL_VS_EYE2CLIP / 4, projection);
        for (int i = 0; i < 4; i++) {
            for (int j = 0; j < 4; j++) {
                for (int k = 0; k < 4; k++) {
                    tcl->mvp[i][j] += projection[i][k] * tcl->modelview[k][j];
                }
            }
        }
    }

    tcl->output_sel = reg(s, SE_TCL_OUTPUT_VTX_SEL);
    tcl->texture_proc = reg(s, SE_TCL_TEXTURE_PROC_CTL);
    for (int i = 0; i < ATI_3D_UNITS; i++) {
        if (unit_field(tcl->output_sel, i) & 8) {
            tcl->generates_tex = true;
            tcl_load_matrix(e3d, unit_field(select1, i), tcl->tex_matrix[i]);
        }
    }

    tcl->light_model = reg(s, SE_TCL_LIGHT_MODEL_CTL);
    if (tcl->light_model & 1) {
        load_material(s, SE_TCL_MATERIAL_EMISSIVE, tcl->emissive);
        load_material(s, SE_TCL_MATERIAL_AMBIENT, tcl->ambient);
        load_material(s, SE_TCL_MATERIAL_DIFFUSE, tcl->diffuse);
        load_material(s, SE_TCL_MATERIAL_SPECULAR, tcl->specular);
        tcl->shininess = reg_float(s, SE_TCL_SHININESS);
        tcl_load_vector(e3d, TCL_VS_GLOBAL_AMBIENT, tcl->global_ambient);
        tcl_load_vector(e3d, TCL_VS_EYE, tcl->eye);
        for (int i = 0; i < 8; i++) {
            TCLLight *light = &tcl->light[tcl->lights];

            light->control = extract32(reg(s, SE_TCL_PER_LIGHT_CTL_0 +
                                              i / 2 * 4), i % 2 * 16, 16);
            if (!(light->control & 1)) {
                continue;
            }
            tcl_load_vector(e3d, TCL_VS_LIGHT_AMBIENT + i, light->ambient);
            tcl_load_vector(e3d, TCL_VS_LIGHT_DIFFUSE + i, light->diffuse);
            tcl_load_vector(e3d, TCL_VS_LIGHT_SPECULAR + i, light->specular);
            tcl_load_vector(e3d, TCL_VS_LIGHT_POSITION + i, light->position);
            tcl_load_vector(e3d, TCL_VS_LIGHT_SPOT + i, light->spot);
            tcl_load_vector(e3d, TCL_VS_LIGHT_ATTENUATION + i,
                            light->attenuation);
            light->exponent = to_float(e3d->tcl_scalar[TCL_SS_SPOT_EXPONENT +
                                                       i]);
            light->cutoff = to_float(e3d->tcl_scalar[TCL_SS_SPOT_CUTOFF + i]);
            light->inv_constant =
                to_float(e3d->tcl_scalar[TCL_SS_1_OVER_CONSTANT + i]);
            tcl->lights++;
        }
        if (reg(s, SE_TCL_UCP_VERT_BLEND_CTL) & BIT(11)) {
            qemu_log_mask(LOG_UNIMP, "ati: two-sided lighting\n");
        }
    }

    tcl->clip_control = reg(s, SE_TCL_UCP_VERT_BLEND_CTL);
    tcl->clip_planes = extract32(tcl->clip_control, 2, ATI_3D_CLIP_PLANES);
    for (int i = 0; i < ATI_3D_CLIP_PLANES; i++) {
        tcl_load_vector(e3d, TCL_VS_CLIP_PLANE + i, tcl->clip_plane[i]);
    }
    tcl->fog_mode = extract32(tcl->clip_control, 8, 2);
    tcl_load_vector(e3d, TCL_VS_FOG, tcl->fog);
    if (tcl->clip_control & (3 << 16)) {
        qemu_log_mask(LOG_UNIMP, "ati: vertex blending\n");
    }
}

/* Where a colour of the material comes from */
static const float *material_source(unsigned int source, const float *state,
                                    const ATIVertex *v)
{
    static const float in_light[4] = { 1.0f, 1.0f, 1.0f, 1.0f };

    switch (source) {
    case 0:
        return in_light;        /* it is part of the colour of the light */
    case 1:
        return state;
    case 2:
        return v->diffuse;
    default:
        return v->specular;
    }
}

static void tcl_light(const TCLState *tcl, ATIVertex *v, const float *position,
                      const float *normal)
{
    unsigned int emissive_source = extract32(tcl->light_model, 16, 2);
    float emissive[4], ambient[4], diffuse[4], specular[4];
    float color[3], highlight[3] = { 0 };
    float viewer[3] = { tcl->eye[0], tcl->eye[1], -tcl->eye[2] };

    memcpy(emissive, material_source(emissive_source, tcl->emissive, v), 16);
    memcpy(ambient, material_source(extract32(tcl->light_model, 18, 2),
                                    tcl->ambient, v), 16);
    memcpy(diffuse, material_source(extract32(tcl->light_model, 20, 2),
                                    tcl->diffuse, v), 16);
    memcpy(specular, material_source(extract32(tcl->light_model, 22, 2),
                                     tcl->specular, v), 16);
    for (int i = 0; i < 3; i++) {
        color[i] = tcl->global_ambient[i] * ambient[i] +
                   (emissive_source ? emissive[i] : 0.0f);
    }
    if (tcl->light_model & BIT(2)) {    /* local viewer */
        for (int i = 0; i < 3; i++) {
            viewer[i] = -position[i];
        }
        normalize3(viewer);
    }

    for (int l = 0; l < tcl->lights; l++) {
        const TCLLight *light = &tcl->light[l];
        float dir[3], strength = 1.0f, n_dot_l;

        memcpy(dir, light->position, sizeof(dir));
        if (light->control & BIT(3)) {  /* not at an infinite distance */
            float distance;

            for (int i = 0; i < 3; i++) {
                dir[i] -= position[i];
            }
            distance = sqrtf(dot3(dir, dir));
            if (light->control & BIT(6)) {
                strength = light->control & BIT(7) ? light->inv_constant :
                    1.0f / (light->attenuation[2] +
                            light->attenuation[1] * distance +
                            light->attenuation[0] * distance * distance);
            }
        }
        normalize3(dir);
        if ((light->control & (BIT(3) | BIT(4))) == (BIT(3) | BIT(4))) {
            float spot = dot3(dir, light->spot);

            if (spot <= 0.0f || spot < light->cutoff) {
                strength = 0.0f;
            } else if (light->exponent != 0.0f) {
                strength *= powf(spot, light->exponent);
            }
        }

        if (light->control & BIT(1)) {
            for (int i = 0; i < 3; i++) {
                color[i] += strength * light->ambient[i] * ambient[i];
            }
        }
        n_dot_l = normal ? dot3(normal, dir) : 0.0f;
        if (!(n_dot_l > 0.0f)) {
            continue;
        }
        for (int i = 0; i < 3; i++) {
            color[i] += strength * n_dot_l * light->diffuse[i] * diffuse[i];
        }
        if ((tcl->light_model & BIT(5)) && (light->control & BIT(2))) {
            float half[3], n_dot_h;

            for (int i = 0; i < 3; i++) {
                half[i] = dir[i] + viewer[i];
            }
            normalize3(half);
            n_dot_h = dot3(normal, half);
            if (n_dot_h > 0.0f) {
                strength *= powf(n_dot_h, tcl->shininess);
                for (int i = 0; i < 3; i++) {
                    highlight[i] += strength * light->specular[i] *
                                    specular[i];
                }
            }
        }
    }

    for (int i = 0; i < 3; i++) {
        if (tcl->light_model & BIT(6)) {        /* one colour for both */
            v->diffuse[i] = saturate(color[i] + highlight[i]);
            v->specular[i] = 0.0f;
        } else {
            v->diffuse[i] = saturate(color[i]);
            v->specular[i] = saturate(highlight[i]);
        }
    }
    v->diffuse[3] = saturate(diffuse[3]);
}

static void tcl_texture(const TCLState *tcl, ATIVertex *v, const float *object,
                        const float *eye, const float *normal)
{
    float in[ATI_3D_UNITS][3];

    memcpy(in, v->tex, sizeof(in));
    for (int i = 0; i < ATI_3D_UNITS; i++) {
        unsigned int select = unit_field(tcl->output_sel, i);
        unsigned int source = unit_field(tcl->texture_proc, i);
        float coord[4] = { 0.0f, 0.0f, 0.0f, 1.0f }, result[4];

        if (!(select & 8)) {
            if (select < ATI_3D_UNITS) {
                memcpy(v->tex[i], in[select], sizeof(in[0]));
            }
            continue;
        }
        switch (source) {
        case 0 ... ATI_3D_UNITS - 1:
            memcpy(coord, in[source], sizeof(in[0]));
            break;
        case 4:
            memcpy(coord, object, sizeof(coord));
            break;
        case 5:
            memcpy(coord, eye, sizeof(coord));
            break;
        case 6:
            memcpy(coord, normal, 3 * sizeof(float));
            break;
        case 7: /* the reflection */
        case 8: /* or just the direction, from the eye */
            memcpy(coord, eye, 3 * sizeof(float));
            normalize3(coord);
            if (source == 7) {
                float d = 2.0f * dot3(coord, normal);

                for (int j = 0; j < 3; j++) {
                    coord[j] -= d * normal[j];
                }
            }
            break;
        default:
            qemu_log_mask(LOG_UNIMP, "ati: source %u for texture coordinates\n",
                          source);
            break;
        }
        if (tcl->texture_proc & BIT(4 + i)) {
            mat_mul_vec(tcl->tex_matrix[i], coord, result);
            memcpy(coord, result, sizeof(coord));
        }
        memcpy(v->tex[i], coord, sizeof(v->tex[i]));
    }
}

/* From object to clip space, and everything that needs the position in others */
static void tcl_vertex(const TCLState *tcl, ATIVertex *v, const float *normal,
                       float *clip)
{
    bool in_model_space = tcl->light_model & BIT(1);
    float object[4], eye[4], eye_normal[3] = { 0.0f, 0.0f, 1.0f };
    float light_normal[3];

    memcpy(object, v->pos, sizeof(object));
    mat_mul_vec(tcl->mvp, object, clip);
    mat_mul_vec(tcl->modelview, object, eye);
    if (normal) {
        float n[4] = { normal[0], normal[1], normal[2], 0.0f }, result[4];

        mat_mul_vec(tcl->normal, n, result);
        memcpy(eye_normal, result, sizeof(eye_normal));
    }

    if (tcl->light_model & 1) {
        memcpy(light_normal, normal && in_model_space ? normal : eye_normal,
               sizeof(light_normal));
        if (tcl->light_model & BIT(3)) {
            normalize3(light_normal);
        } else if (tcl->light_model & BIT(4)) {
            for (int i = 0; i < 3; i++) {
                light_normal[i] *= tcl->eye[3];
            }
        }
        tcl_light(tcl, v, in_model_space ? object : eye,
                  normal ? light_normal : NULL);
    }
    if (tcl->generates_tex) {
        normalize3(eye_normal);
        tcl_texture(tcl, v, object, eye, eye_normal);
    }
    if (tcl->fog_mode) {
        bool is_range = tcl->clip_control & BIT(10);
        float distance = is_range ? sqrtf(dot3(eye, eye)) : fabsf(eye[2]);
        float factor;

        switch (tcl->fog_mode) {
        case 1:
            factor = expf(tcl->fog[2] * distance);
            break;
        case 2:
            factor = expf(tcl->fog[2] * distance * distance);
            break;
        default:
            factor = tcl->fog[1] + tcl->fog[2] * distance;
            break;
        }
        v->specular[3] = saturate(factor);
    }
    for (int i = 0; i < ATI_3D_CLIP_PLANES; i++) {
        const float *plane = tcl->clip_plane[i];
        const float *p = tcl->clip_control & 1 ? clip :
                         tcl->clip_control & 2 ? object : eye;

        if (tcl->clip_planes & BIT(i)) {
            v->clip[i] = dot3(plane, p) + plane[3] * p[3];
        }
    }
}

/*
 * Vertices
 */

static unsigned int vertex_dwords(uint32_t format)
{
    unsigned int n = 2;

    n += (format & VTX_Z0) != 0;
    n += (format & VTX_W0) != 0;
    n += (format & VTX_N0) ? 3 : 0;
    n += (format & VTX_FPCOLOR) ? 3 : 0;
    n += (format & VTX_FPALPHA) != 0;
    n += (format & VTX_PKCOLOR) != 0;
    n += (format & VTX_FPSPEC) ? 3 : 0;
    n += (format & VTX_FPFOG) != 0;
    n += (format & VTX_PKSPEC) != 0;
    for (int i = 0; i < ARRAY_SIZE(vtx_tex); i++) {
        n += (format & vtx_tex[i].st) ? 2 : 0;
        n += (format & vtx_tex[i].q) != 0;
    }
    return n;
}

static const uint32_t *load_color(const uint32_t *d, bool is_rgba, float *rgb)
{
    rgb[is_rgba ? 0 : 2] = to_float(d[0]);
    rgb[1] = to_float(d[1]);
    rgb[is_rgba ? 2 : 0] = to_float(d[2]);
    return d + 3;
}

static void unpack_color(uint32_t color, bool is_rgba, float *rgba)
{
    if (is_rgba) {
        color = (color & 0xff00ff00) | extract32(color, 0, 8) << 16 |
                extract32(color, 16, 8);
    }
    unpack_argb(color, rgba);
}

static void decode_vertex(ATIVGAState *s, const TCLState *tcl, uint32_t format,
                          bool is_rgba, const uint32_t *d, ATIVertex *v)
{
    uint32_t coord_fmt = reg(s, SE_COORD_FMT);
    uint32_t se_cntl = reg(s, SE_CNTL);
    float w0 = 1.0f, normal[3];
    float inv_w;

    memset(v, 0, sizeof(*v));
    v->pos[0] = to_float(*d++);
    v->pos[1] = to_float(*d++);
    if (format & VTX_Z0) {
        v->pos[2] = to_float(*d++);
    }
    if (format & VTX_W0) {
        w0 = to_float(*d++);
    }
    if (format & VTX_N0) {
        for (int i = 0; i < 3; i++) {
            normal[i] = to_float(*d++);
        }
    }
    for (int i = 0; i < 4; i++) {
        v->diffuse[i] = 1.0f;
    }
    if (format & VTX_FPCOLOR) {
        d = load_color(d, is_rgba, v->diffuse);
    }
    if (format & VTX_FPALPHA) {
        v->diffuse[3] = to_float(*d++);
    }
    if (format & VTX_PKCOLOR) {
        unpack_color(*d++, is_rgba, v->diffuse);
    }
    v->specular[3] = 1.0f;
    if (format & VTX_FPSPEC) {
        d = load_color(d, is_rgba, v->specular);
    }
    if (format & VTX_FPFOG) {
        v->specular[3] = to_float(*d++);
    }
    if (format & VTX_PKSPEC) {
        unpack_color(*d++, is_rgba, v->specular);
    }
    for (int i = 0; i < ATI_3D_UNITS; i++) {
        if (format & vtx_tex[i].st) {
            v->tex[i][0] = to_float(*d++);
            v->tex[i][1] = to_float(*d++);
        }
        v->tex[i][2] = format & vtx_tex[i].q ? to_float(*d++) : 1.0f;
    }

    if (tcl->enabled) {
        float clip[4];

        v->pos[3] = w0;
        tcl_vertex(tcl, v, format & VTX_N0 ? normal : NULL, clip);
        /* The sign of w is needed to clip what is behind the viewer */
        if (fabsf(clip[3]) < 1e-12f) {
            clip[3] = clip[3] < 0.0f ? -1e-12f : 1e-12f;
        }
        inv_w = 1.0f / clip[3];
        for (int i = 0; i < 3; i++) {
            v->pos[i] = clip[i] * inv_w;
        }
    } else {
        inv_w = w0;
        if ((coord_fmt & SE_VTX_W0_IS_NOT_1_OVER_W0) && w0 != 0.0f) {
            inv_w = 1.0f / w0;
        }
        /* The renderer wants what the pre-multiplied ones are */
        if (!(coord_fmt & SE_VTX_XY_PRE_MULT) && inv_w != 0.0f) {
            v->pos[0] *= inv_w;
            v->pos[1] *= inv_w;
        }
        if (!(coord_fmt & SE_VTX_Z_PRE_MULT) && inv_w != 0.0f) {
            v->pos[2] *= inv_w;
        }
    }
    v->pos[3] = inv_w;

    /* and the texture coordinates before that */
    for (int i = 0; i < ATI_3D_UNITS; i++) {
        if ((coord_fmt & SE_VTX_ST_PRE_MULT(i)) && inv_w != 0.0f) {
            v->tex[i][0] /= inv_w;
            v->tex[i][1] /= inv_w;
            if (format & vtx_tex[i].q) {
                v->tex[i][2] /= inv_w;
            }
        }
    }

    if (se_cntl & SE_VPORT_XY_XFORM_ENABLE) {
        v->pos[0] = v->pos[0] * reg_float(s, SE_VPORT_XSCALE) +
                    reg_float(s, SE_VPORT_XOFFSET);
        v->pos[1] = v->pos[1] * reg_float(s, SE_VPORT_YSCALE) +
                    reg_float(s, SE_VPORT_YOFFSET);
    }
    if (se_cntl & SE_VPORT_Z_XFORM_ENABLE) {
        v->pos[2] = v->pos[2] * reg_float(s, SE_VPORT_ZSCALE) +
                    reg_float(s, SE_VPORT_ZOFFSET);
    }
}

/*
 * A rectangle is given by three corners, usually in the order around it. So the
 * one that is missing is opposite to the second one. It is the one opposite to
 * the first one if that has the right angle.
 */
static void add_rectangle(ATIVertex *out, const ATIVertex *v)
{
    bool first_is_corner =
        (v[0].pos[0] == v[1].pos[0] && v[0].pos[1] == v[2].pos[1]) ||
        (v[0].pos[0] == v[2].pos[0] && v[0].pos[1] == v[1].pos[1]);
    const ATIVertex *corner = first_is_corner ? &v[0] : &v[1];
    const ATIVertex *before = first_is_corner ? &v[2] : &v[0];
    const ATIVertex *after = first_is_corner ? &v[1] : &v[2];
    ATIVertex last = *after;

    for (int i = 0; i < 2; i++) {
        last.pos[i] = before->pos[i] + after->pos[i] - corner->pos[i];
        for (int j = 0; j < ATI_3D_UNITS; j++) {
            last.tex[j][i] = before->tex[j][i] + after->tex[j][i] -
                             corner->tex[j][i];
        }
    }
    out[0] = *before;
    out[1] = *corner;
    out[2] = *after;
    out[3] = *before;
    out[4] = *after;
    out[5] = last;
}

/*
 * Turn the primitives which GL does not have into triangles. Returns the
 * number of vertices, and replaces the array if there are more of them.
 */
static unsigned int convert_primitive(unsigned int type, ATIVertex **vertices,
                                      unsigned int n, ATIPrimitive *primitive)
{
    static const uint8_t quad[6] = { 0, 1, 2, 0, 2, 3 };
    const ATIVertex *in = *vertices;
    ATIVertex *out;
    unsigned int count = 0;

    *primitive = ATI_PRIM_TRIANGLES;
    switch (type) {
    case 1:
        *primitive = ATI_PRIM_POINTS;
        return n;
    case 2:
        *primitive = ATI_PRIM_LINES;
        return n;
    case 3:
        *primitive = ATI_PRIM_LINE_STRIP;
        return n;
    case 4:
        return n;
    case 5:
    case 15: /* polygon */
        *primitive = ATI_PRIM_TRIANGLE_FAN;
        return n;
    case 6:
    case 14: /* quad strip */
        *primitive = ATI_PRIM_TRIANGLE_STRIP;
        return n;
    case 12:
        *primitive = ATI_PRIM_LINE_LOOP;
        return n;
    case 8: /* rectangles */
        out = g_new(ATIVertex, n / 3 * 6);
        for (unsigned int i = 0; i + 3 <= n; i += 3) {
            add_rectangle(&out[count], &in[i]);
            count += 6;
        }
        break;
    case 13: /* quads */
        out = g_new(ATIVertex, n / 4 * 6);
        for (unsigned int i = 0; i + 4 <= n; i += 4) {
            for (int j = 0; j < 6; j++) {
                out[count++] = in[i + quad[j]];
            }
        }
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "ati: 3D primitive %u\n", type);
        return 0;
    }
    g_free(*vertices);
    *vertices = out;
    return count;
}

/* Takes the vertices */
static void draw(ATIVGAState *s, uint32_t vf_cntl, ATIVertex *vertices,
                 unsigned int n)
{
    ATI3DState *e3d = s->r100->e3d;
    ATIDrawState state = {
        .pp_cntl = reg(s, PP_CNTL),
        .pp_misc = reg(s, PP_MISC),
        .pp_fog_color = reg(s, PP_FOG_COLOR),
        .re_top_left = reg(s, RE_TOP_LEFT),
        .re_width_height = reg(s, RE_WIDTH_HEIGHT),
        .re_solid_color = reg(s, RE_SOLID_COLOR),
        .rb3d_cntl = reg(s, RB3D_CNTL),
        .rb3d_blendcntl = reg(s, RB3D_BLENDCNTL),
        .rb3d_zstencilcntl = reg(s, RB3D_ZSTENCILCNTL),
        .rb3d_stencilrefmask = reg(s, RB3D_STENCILREFMASK),
        .rb3d_ropcntl = reg(s, RB3D_ROPCNTL),
        .rb3d_planemask = reg(s, RB3D_CNTL) & RB3D_PLANE_MASK_ENABLE ?
                          reg(s, RB3D_PLANEMASK) : 0xffffffff,
        .se_cntl = reg(s, SE_CNTL),
        .zbias_factor = reg_float(s, SE_ZBIAS_FACTOR),
        .zbias_constant = reg_float(s, SE_ZBIAS_CONSTANT),
        .depth_addr = reg(s, RB3D_DEPTHOFFSET) & ~15U,
        .is_transformed = e3d->tcl.enabled,
        .has_clip_planes = e3d->tcl.clip_planes != 0,
    };
    uint32_t coord_fmt = reg(s, SE_COORD_FMT);
    ATIPrimitive primitive;
    ATITarget *target;
    ATIImage image;

    n = convert_primitive(vf_cntl & VF_PRIM_TYPE, &vertices, n, &primitive);
    if (!n || !decode_target(s, &image)) {
        g_free(vertices);
        return;
    }
    if (e3d->texture_bytes > TEXTURE_BYTES_MAX) {
        memset(e3d->textures, 0, ATI_3D_TEXTURES * sizeof(*e3d->textures));
        e3d->texture_bytes = 0;
        ati_gl_drop_textures(e3d->renderer);
    }
    for (int i = 0; i < ATI_3D_UNITS; i++) {
        uint32_t base = i * PP_TX_STRIDE;

        state.unit[i].cblend = reg(s, PP_TXCBLEND_0 + base);
        state.unit[i].ablend = reg(s, PP_TXABLEND_0 + base);
        state.unit[i].tfactor = reg(s, PP_TFACTOR_0 + base);
        if (state.pp_cntl & (PP_TEX_0_ENABLE << i)) {
            int texture = texture_get(s, i);

            if (texture >= 0) {
                state.unit[i].enabled = true;
                state.unit[i].texture = texture;
                state.unit[i].txfilter = reg(s, PP_TXFILTER_0 + base);
                state.unit[i].txformat = reg(s, PP_TXFORMAT_0 + base);
                if (coord_fmt & SE_VTX_ST_NONPARAMETRIC(i)) {
                    const ATITexture *t = &e3d->textures[texture].info;

                    for (unsigned int j = 0; j < n; j++) {
                        vertices[j].tex[i][0] /= t->level[0].width;
                        vertices[j].tex[i][1] /= t->level[0].height;
                    }
                }
            }
        }
    }

    trace_ati_r100_draw(vf_cntl & VF_PRIM_TYPE, n, image.addr, image.format,
                        state.rb3d_cntl, state.pp_cntl);
    target = target_get(s, &image);
    ati_gl_draw(e3d->renderer, target_index(e3d, target), &state, primitive,
                vertices, n);
    target_changed(target, extract32(state.re_top_left, 16, 11),
                   extract32(state.re_width_height, 16, 11));
    wait_for_renderer(s, NULL);
}

/*
 * Read vertices from memory and draw them. The index is NULL for all of them
 * in order. Every array has a part of each vertex.
 */
static void draw_arrays(ATIVGAState *s, uint32_t format, uint32_t vf_cntl,
                        const struct ATIVertexArray *array,
                        unsigned int arrays, const uint16_t *index,
                        unsigned int n)
{
    ATI3DState *e3d = s->r100->e3d;
    unsigned int dwords = vertex_dwords(format);
    unsigned int swap = reg(s, SE_CNTL_STATUS) & SE_VC_SWAP;
    bool is_rgba = vf_cntl & VF_COLOR_ORDER_RGBA;
    unsigned int first = 0, count = n;
    g_autofree uint32_t *gathered = NULL;
    ATIVertex *vertices;
    bool by_index;

    if (!n) {
        return;
    }
    if (index) {
        unsigned int last = 0;

        first = UINT16_MAX;
        for (unsigned int i = 0; i < n; i++) {
            first = MIN(first, index[i]);
            last = MAX(last, index[i]);
        }
        count = last - first + 1;
    }
    /* Don't read a large range for the sake of a few vertices in it */
    by_index = index && count > 4 * n + 64;
    if (by_index) {
        count = n;
    }

    gathered = g_new0(uint32_t, (size_t)count * dwords);
    for (unsigned int a = 0, pos = 0; a < arrays; a++) {
        unsigned int part = MIN(array[a].count, dwords - pos);
        unsigned int stride = array[a].stride;
        g_autofree uint32_t *data = NULL;

        if (by_index) {
            for (unsigned int i = 0; i < n; i++) {
                ati_mem_read(s, array[a].addr + index[i] * stride * 4,
                             &gathered[(size_t)i * dwords + pos], part * 4);
            }
        } else {
            size_t len = (size_t)(count - 1) * stride + part;

            data = g_new(uint32_t, len);
            ati_mem_read(s, array[a].addr + first * stride * 4, data, len * 4);
            for (unsigned int i = 0; i < count; i++) {
                memcpy(&gathered[(size_t)i * dwords + pos],
                       &data[(size_t)i * stride], part * 4);
            }
        }
        pos += part;
    }
    for (size_t i = 0; i < (size_t)count * dwords; i++) {
        gathered[i] = ati_swap32(le32_to_cpu(gathered[i]), swap);
    }

    tcl_setup(s, vf_cntl);
    vertices = g_new(ATIVertex, n);
    if (!index || by_index || count > n) {
        for (unsigned int i = 0; i < n; i++) {
            size_t v = index && !by_index ? index[i] - first : i;

            decode_vertex(s, &e3d->tcl, format, is_rgba,
                          &gathered[v * dwords], &vertices[i]);
        }
    } else {
        /* Vertices are used more than once, decode each of them once */
        g_autofree ATIVertex *unique = g_new(ATIVertex, count);

        for (unsigned int i = 0; i < count; i++) {
            decode_vertex(s, &e3d->tcl, format, is_rgba,
                          &gathered[(size_t)i * dwords], &unique[i]);
        }
        for (unsigned int i = 0; i < n; i++) {
            vertices[i] = unique[index[i] - first];
        }
    }
    draw(s, vf_cntl, vertices, n);
}

/* Up to n vertices or indices, as many as the control word says */
static unsigned int vf_count(uint32_t vf_cntl, unsigned int n)
{
    return MIN(vf_cntl >> 16, n);
}

static uint16_t *unpack_index(const uint32_t *d, unsigned int n)
{
    uint16_t *index = g_new(uint16_t, n + 1);

    for (unsigned int i = 0; i < n; i++) {
        index[i] = extract32(d[i / 2], i % 2 * 16, 16);
    }
    return index;
}

/* 3D_DRAW_VBUF and 3D_DRAW_INDX use the arrays from 3D_LOAD_VBPNTR */
static void draw_loaded_arrays(ATIVGAState *s, uint32_t format,
                               uint32_t vf_cntl, const uint16_t *index,
                               unsigned int n)
{
    ATI3DState *e3d = s->r100->e3d;
    unsigned int dwords = vertex_dwords(format);
    unsigned int total = 0;

    for (int i = 0; i < e3d->arrays; i++) {
        total += e3d->array[i].count;
    }
    if (!total) {
        return;
    }
    if (total != dwords) {
        /* One array with everything */
        struct ATIVertexArray array = e3d->array[0];

        array.count = dwords;
        if (!array.stride) {
            array.stride = dwords;
        }
        draw_arrays(s, format, vf_cntl, &array, 1, index, n);
    } else {
        draw_arrays(s, format, vf_cntl, e3d->array, e3d->arrays, index, n);
    }
}

/* 3D_DRAW_IMMD: the vertices are in the packet */
static void draw_immediate(ATIVGAState *s, const uint32_t *d, unsigned int n)
{
    ATI3DState *e3d = s->r100->e3d;
    unsigned int dwords = vertex_dwords(d[0]);
    unsigned int count = vf_count(d[1], (n - 2) / dwords);
    ATIVertex *vertices = g_new(ATIVertex, count);

    tcl_setup(s, d[1]);
    for (unsigned int i = 0; i < count; i++) {
        decode_vertex(s, &e3d->tcl, d[0], d[1] & VF_COLOR_ORDER_RGBA,
                      &d[2 + i * dwords], &vertices[i]);
    }
    draw(s, d[1], vertices, count);
}

static void load_arrays(ATI3DState *e3d, const uint32_t *d, unsigned int n)
{
    unsigned int count = MIN(d[0] & 0x1f, ARRAY_SIZE(e3d->array));

    /* A dword for the layout of two arrays, then their addresses */
    for (unsigned int i = 0; i < count; i++) {
        unsigned int layout = 1 + i / 2 * 3;
        unsigned int addr = layout + 1 + i % 2;

        if (addr >= n) {
            count = i;
            break;
        }
        e3d->array[i].count = extract32(d[layout], i % 2 * 16, 7);
        e3d->array[i].stride = extract32(d[layout], i % 2 * 16 + 8, 7);
        e3d->array[i].addr = d[addr];
    }
    e3d->arrays = count;
}

/*
 * 3D_CLEAR_ZMASK clears tiles of the depth buffer: the first one, how many, and
 * a mask. A count of 0 is all of them. The driver of Mac OS clears 2400 tiles
 * for 640x480, so one of them has 128 pixels. Whole rows are cleared here.
 */
static void clear_depth(ATIVGAState *s, const uint32_t *d)
{
    ATI3DState *e3d = s->r100->e3d;
    uint32_t value = reg(s, RB3D_DEPTHCLEARVALUE);
    bool is_16_bit = !(reg(s, RB3D_ZSTENCILCNTL) & 15);
    uint64_t first = 0, last = ATI_3D_MAX_SIZE;
    ATIImage image;
    ATITarget *target;

    if (!decode_target(s, &image)) {
        return;
    }
    if (d[1]) {
        first = MIN(d[0] * 128ULL / image.width, ATI_3D_MAX_SIZE);
        last = MIN(DIV_ROUND_UP((d[0] + (uint64_t)d[1]) * 128, image.width),
                   ATI_3D_MAX_SIZE);
    }
    if (first >= last) {
        return;
    }
    target = target_get(s, &image);
    ati_gl_clear_depth(e3d->renderer, target_index(e3d, target),
                       reg(s, RB3D_DEPTHOFFSET) & ~15U,
                       is_16_bit ? (value & 0xffff) / 65535.0f :
                                   (value & 0xffffff) / 16777215.0f,
                       is_16_bit ? -1 : value >> 24, first, last - first);
    wait_for_renderer(s, NULL);
}

void ati_3d_packet(ATIVGAState *s, uint8_t op, const uint32_t *d,
                   unsigned int n)
{
    ATI3DState *e3d = s->r100->e3d;
    g_autofree uint16_t *index = NULL;
    unsigned int count;

    if (!e3d) {
        return;
    }
    switch (op) {
    case 0x23: /* 3D_RNDR_GEN_INDX_PRIM: address, highest index, format */
        if (n >= 4) {
            struct ATIVertexArray array = {
                .addr = d[0],
                .count = vertex_dwords(d[2]),
                .stride = vertex_dwords(d[2]),
            };

            count = d[3] >> 16;
            if ((d[3] & VF_WALK) == VF_WALK_INDICES) {
                count = vf_count(d[3], (n - 4) * 2);
                index = unpack_index(d + 4, count);
            }
            draw_arrays(s, d[2], d[3], &array, 1, index, count);
        }
        break;
    case 0x25: /* the same as the next one, for the driver of Mac OS */
    case 0x29: /* 3D_DRAW_IMMD */
        if (n >= 2) {
            draw_immediate(s, d, n);
        }
        break;
    case 0x28: /* 3D_DRAW_VBUF */
        if (n >= 2) {
            draw_loaded_arrays(s, d[0], d[1], NULL, d[1] >> 16);
        }
        break;
    case 0x2a: /* 3D_DRAW_INDX */
        if (n >= 2) {
            count = vf_count(d[1], (n - 2) * 2);
            index = unpack_index(d + 2, count);
            draw_loaded_arrays(s, d[0], d[1], index, count);
        }
        break;
    case 0x2f: /* 3D_LOAD_VBPNTR */
        load_arrays(e3d, d, n);
        break;
    case 0x32: /* 3D_CLEAR_ZMASK */
        if (n >= 2) {
            clear_depth(s, d);
        }
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "ati: 3D packet 0x%02x\n", op);
        break;
    }
}

void ati_3d_reg_write(ATIVGAState *s, uint32_t addr, uint32_t data)
{
    ATI3DState *e3d = s->r100->e3d;

    if (!e3d) {
        return;
    }
    switch (addr) {
    case SE_TCL_VECTOR_INDX_REG:
        e3d->vector_index = extract32(data, 0, 8);
        e3d->vector_stride = MAX(extract32(data, 16, 8), 1);
        e3d->vector_dword = 0;
        break;
    case SE_TCL_VECTOR_DATA_REG:
        e3d->tcl_vector[e3d->vector_index * 4 + e3d->vector_dword] = data;
        if (++e3d->vector_dword == 4) {
            e3d->vector_dword = 0;
            e3d->vector_index = (e3d->vector_index + e3d->vector_stride) %
                                TCL_VECTORS;
        }
        break;
    case SE_TCL_SCALAR_INDX_REG:
        e3d->scalar_index = extract32(data, 0, 9);
        e3d->scalar_stride = MAX(extract32(data, 16, 8), 1);
        break;
    case SE_TCL_SCALAR_DATA_REG:
        e3d->tcl_scalar[e3d->scalar_index] = data;
        e3d->scalar_index = (e3d->scalar_index + e3d->scalar_stride) %
                            TCL_SCALARS;
        break;
    }
}

void ati_3d_reset(ATIVGAState *s)
{
    ATI3DState *e3d = s->r100->e3d;

    if (!e3d) {
        return;
    }
    ati_3d_forget_targets(s);
    e3d->arrays = 0;
    e3d->vector_index = 0;
    e3d->vector_dword = 0;
    e3d->scalar_index = 0;
    memset(e3d->tcl_vector, 0, sizeof(e3d->tcl_vector));
    memset(e3d->tcl_scalar, 0, sizeof(e3d->tcl_scalar));
}

/* Without a renderer the draw packets do nothing, and everything else works */
void ati_3d_init(ATIVGAState *s)
{
    Error *err = NULL;
    ATIRenderer *renderer = ati_gl_new(&err);
    ATI3DState *e3d;

    if (!renderer) {
        warn_reportf_err(err, "ati-vga: no 3D acceleration: ");
        return;
    }
    e3d = g_new0(ATI3DState, 1);
    e3d->renderer = renderer;
    e3d->textures = g_new0(ATITextureEntry, ATI_3D_TEXTURES);
    e3d->page_age = g_new0(uint64_t, DIV_ROUND_UP(s->vga.vram_size, 4096));
    e3d->page_is_dirty = g_new0(bool, DIV_ROUND_UP(s->vga.vram_size, 4096));
    s->r100->e3d = e3d;
}

void ati_3d_exit(ATIVGAState *s)
{
    ATI3DState *e3d = s->r100->e3d;

    if (!e3d) {
        return;
    }
    ati_3d_forget_targets(s);
    ati_gl_free(e3d->renderer);
    g_free(e3d->page_is_dirty);
    g_free(e3d->page_age);
    g_free(e3d->textures);
    g_free(e3d);
    s->r100->e3d = NULL;
}
