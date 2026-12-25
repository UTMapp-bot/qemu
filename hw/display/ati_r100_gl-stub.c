/*
 * QEMU ATI Radeon R100 emulation: no renderer
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "ati_r100_3d.h"

ATIRenderer *ati_gl_new(Error **errp)
{
    error_setg(errp, "QEMU was built without OpenGL");
    return NULL;
}

void ati_gl_free(ATIRenderer *r)
{
    g_assert_not_reached();
}

void ati_gl_upload(ATIRenderer *r, int target, const ATIImage *image,
                   uint8_t *data)
{
    g_assert_not_reached();
}

void ati_gl_texture(ATIRenderer *r, int texture, const ATITexture *t,
                    uint8_t *data)
{
    g_assert_not_reached();
}

void ati_gl_drop_textures(ATIRenderer *r)
{
    g_assert_not_reached();
}

void ati_gl_draw(ATIRenderer *r, int target, const ATIDrawState *state,
                 ATIPrimitive primitive, ATIVertex *vertices, unsigned int n)
{
    g_assert_not_reached();
}

void ati_gl_fill(ATIRenderer *r, int target, int x, int y, int width,
                 int height, uint32_t pixel)
{
    g_assert_not_reached();
}

void ati_gl_clear_depth(ATIRenderer *r, int target, uint32_t depth_addr,
                        float depth, int stencil, int y, int height)
{
    g_assert_not_reached();
}

ATIFrame *ati_gl_read(ATIRenderer *r, int target, const ATIImage *image,
                      unsigned int row, unsigned int rows)
{
    g_assert_not_reached();
}

void ati_gl_free_frame(ATIFrame *frame)
{
    g_assert_not_reached();
}

bool ati_gl_must_wait(ATIRenderer *r, const ATIFrame *frame)
{
    g_assert_not_reached();
}

void ati_gl_wait(ATIRenderer *r, const ATIFrame *frame)
{
    g_assert_not_reached();
}

bool ati_gl_is_idle(ATIRenderer *r)
{
    g_assert_not_reached();
}
