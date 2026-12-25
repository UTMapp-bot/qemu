/*
 * QEMU ATI Radeon R100 emulation: interface to the renderer
 *
 * Copyright (c) 2026 RetroBoot contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The device (ati_r100_3d.c) decodes packets and registers and queues commands.
 * The renderer (ati_r100_gl.c) runs them on its own thread, which has the GL
 * context. It never accesses the memory of the guest: textures and buffers come
 * with a command and finished frames are copied by the device.
 */

#ifndef ATI_R100_3D_H
#define ATI_R100_3D_H

#include "qemu/bitops.h"
#include "qemu/bswap.h"

/* Limits of the chip, for buffers as well as textures */
#define ATI_3D_MAX_SIZE     2048
#define ATI_3D_LEVELS       12
#define ATI_3D_UNITS        3
#define ATI_3D_CLIP_PLANES  6
/* Buffers and textures that the renderer keeps */
#define ATI_3D_TARGETS      8
#define ATI_3D_TEXTURES     4096

typedef enum ATIFormat {
    ATI_FORMAT_NONE,
    ATI_FORMAT_ARGB1555,
    ATI_FORMAT_RGB565,
    ATI_FORMAT_ARGB4444,
    ATI_FORMAT_ARGB8888,
    ATI_FORMAT_RGBA8888,
    ATI_FORMAT_RGB332,
    ATI_FORMAT_I8,
    ATI_FORMAT_Y8,
    ATI_FORMAT_AI88,
    ATI_FORMAT_VYUY,
    ATI_FORMAT_YVYU,
} ATIFormat;

typedef struct ATIImage {
    uint32_t addr;              /* of the memory controller */
    uint32_t pitch;             /* bytes */
    uint16_t width, height;
    uint8_t format;
    uint8_t swap;               /* to little endian: XOR for the byte offset */
} ATIImage;

typedef struct ATITexture {
    uint8_t format;
    uint8_t swap;
    uint8_t levels;
    struct {
        uint32_t offset, pitch;
        uint16_t width, height;
    } level[ATI_3D_LEVELS];
    uint32_t len;
    uint32_t host_len;          /* what it takes in the renderer */
} ATITexture;

typedef struct ATIVertex {
    float pos[4];               /* x and y in pixels, z, 1/w */
    float diffuse[4];           /* RGBA */
    float specular[4];          /* RGB and the fog factor */
    float tex[ATI_3D_UNITS][3]; /* s, t, q */
    float clip[ATI_3D_CLIP_PLANES]; /* distance, negative is outside */
} ATIVertex;

/*
 * The registers which describe the pipeline, and what they refer to. This is
 * compared as memory, so there must be no padding.
 */
typedef struct ATIDrawState {
    uint32_t pp_cntl, pp_misc, pp_fog_color;
    uint32_t re_top_left, re_width_height, re_solid_color;
    uint32_t rb3d_cntl, rb3d_blendcntl, rb3d_zstencilcntl;
    uint32_t rb3d_stencilrefmask, rb3d_ropcntl, rb3d_planemask;
    uint32_t se_cntl;
    float zbias_factor, zbias_constant;
    uint32_t depth_addr;
    struct {
        uint16_t enabled;
        uint16_t texture;
        uint32_t txfilter, txformat;
        uint32_t cblend, ablend, tfactor;
    } unit[ATI_3D_UNITS];
    uint16_t is_transformed;    /* w can be negative, and z out of range */
    uint16_t has_clip_planes;
} ATIDrawState;

typedef enum ATIPrimitive {
    ATI_PRIM_POINTS,
    ATI_PRIM_LINES,
    ATI_PRIM_LINE_STRIP,
    ATI_PRIM_LINE_LOOP,
    ATI_PRIM_TRIANGLES,
    ATI_PRIM_TRIANGLE_STRIP,
    ATI_PRIM_TRIANGLE_FAN,
} ATIPrimitive;

/* Rows of a buffer on their way back to the device */
typedef struct ATIFrame {
    unsigned int row, rows;
    uint8_t *data;
    size_t len;
    bool done;
} ATIFrame;

typedef struct ATIRenderer ATIRenderer;

/* The byte swaps which the engines have: none, 16 bits, 32 bits, halves */
static inline uint32_t ati_swap32(uint32_t value, unsigned int mode)
{
    switch (mode & 3) {
    case 1:
        return rol32(bswap32(value), 16);
    case 2:
        return bswap32(value);
    case 3:
        return rol32(value, 16);
    default:
        return value;
    }
}

static inline unsigned int ati_format_bpp(ATIFormat format)
{
    switch (format) {
    case ATI_FORMAT_RGB332:
    case ATI_FORMAT_I8:
    case ATI_FORMAT_Y8:
        return 1;
    case ATI_FORMAT_ARGB1555:
    case ATI_FORMAT_RGB565:
    case ATI_FORMAT_ARGB4444:
    case ATI_FORMAT_AI88:
    case ATI_FORMAT_VYUY:
    case ATI_FORMAT_YVYU:
        return 2;
    case ATI_FORMAT_ARGB8888:
    case ATI_FORMAT_RGBA8888:
        return 4;
    default:
        return 0;
    }
}

ATIRenderer *ati_gl_new(Error **errp);
void ati_gl_free(ATIRenderer *r);

/*
 * These queue a command. The renderer frees data and vertices. Targets and
 * textures have the number that the device gives them.
 */
void ati_gl_upload(ATIRenderer *r, int target, const ATIImage *image,
                   uint8_t *data);
void ati_gl_texture(ATIRenderer *r, int texture, const ATITexture *t,
                    uint8_t *data);
void ati_gl_drop_textures(ATIRenderer *r);
void ati_gl_draw(ATIRenderer *r, int target, const ATIDrawState *state,
                 ATIPrimitive primitive, ATIVertex *vertices, unsigned int n);
void ati_gl_fill(ATIRenderer *r, int target, int x, int y, int width,
                 int height, uint32_t pixel);
void ati_gl_clear_depth(ATIRenderer *r, int target, uint32_t depth_addr,
                        float depth, int stencil, int y, int height);
ATIFrame *ati_gl_read(ATIRenderer *r, int target, const ATIImage *image,
                      unsigned int row, unsigned int rows);
void ati_gl_free_frame(ATIFrame *frame);

/* Wait for a frame, or with NULL until there is room for more commands */
bool ati_gl_must_wait(ATIRenderer *r, const ATIFrame *frame);
void ati_gl_wait(ATIRenderer *r, const ATIFrame *frame);
bool ati_gl_is_idle(ATIRenderer *r);

#endif /* ATI_R100_3D_H */
