/*
 * QEMU ATI Radeon R100 emulation: renderer for OpenGL ES 3.0
 *
 * Copyright (c) 2026 RetroBoot contributors
 * Copyright (c) 2026 Bruno Castelló
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Runs the commands of the 3D engine on a thread with a context of its own,
 * which needs no window. All drawing goes to textures.
 */

#include "qemu/osdep.h"
#include <epoxy/gl.h>
#include <epoxy/egl.h>
#include "qapi/error.h"
#include "qemu/lockable.h"
#include "qemu/thread.h"
#include "qemu/units.h"
#include "qemu/queue.h"
#include "ati_r100_3d.h"

/* The device has to wait when more than this is in the queue */
#define QUEUE_COMMANDS_MAX  4096
#define QUEUE_BYTES_MAX     (64 * MiB)
#define DRAW_BYTES_MAX      (1 * MiB)   /* of draws that are joined */

#define DEPTH_BUFFERS       ATI_3D_TARGETS

typedef enum ATICommandType {
    CMD_UPLOAD,
    CMD_TEXTURE,
    CMD_DROP_TEXTURES,
    CMD_DRAW,
    CMD_FILL,
    CMD_CLEAR_DEPTH,
    CMD_READ,
    CMD_QUIT,
} ATICommandType;

typedef struct ATICommand {
    ATICommandType type;
    int target;
    size_t len;                 /* memory that this uses */
    uint8_t *data;
    union {
        ATIImage image;
        struct {
            int number;
            ATITexture info;
        } texture;
        struct {
            ATIDrawState state;
            ATIPrimitive primitive;
            unsigned int vertices;
        } draw;
        struct {
            int x, y, width, height;
            uint32_t pixel;
        } fill;
        struct {
            uint32_t addr;
            float depth;
            int stencil;
            int y, height;
        } clear;
        ATIFrame *frame;
    };
    QSIMPLEQ_ENTRY(ATICommand) next;
} ATICommand;

typedef struct GLTarget {
    ATIImage image;
    GLuint texture;
    GLuint framebuffer;
    int width;
    int depth;                  /* attached depth buffer, or -1 */
} GLTarget;

typedef struct GLDepth {
    uint32_t addr;
    int width;                  /* 0 if this is not used */
    GLuint renderbuffer;
    uint64_t last_use;
} GLDepth;

struct ATIRenderer {
    QemuThread thread;
    QemuMutex lock;
    QemuCond wake;              /* there is a new command */
    QemuCond done;              /* a command is finished */
    QSIMPLEQ_HEAD(, ATICommand) queue;
    unsigned int queue_commands;
    size_t queue_bytes;
    bool is_ready;
    Error *err;

    /* Only for the thread */
    EGLDisplay display;
    EGLContext context;
    GLuint program, vertex_array, vertex_buffer;
    GLint u_size, u_transformed, u_clip;
    GLint u_color_args, u_color_op, u_alpha_args, u_alpha_op, u_factor;
    GLint u_stages, u_textures, u_opaque, u_alpha_mask;
    GLint u_flat, u_solid, u_solid_color, u_specular;
    GLint u_alpha_func, u_alpha_ref, u_fog_source, u_fog_color;
    GLTarget target[ATI_3D_TARGETS];
    GLDepth depth[DEPTH_BUFFERS];
    uint64_t use_count;
    GLuint textures[ATI_3D_TEXTURES];
    GLuint no_texture;          /* for the units that are not used */
    uint8_t *pixels;
    size_t pixels_len;
};

/*
 * Pixel formats
 */

/*
 * Rows start at a multiple of 4 bytes, so the XOR for the swap of an address is
 * also the one for the offset in a row.
 */
static uint32_t load_pixel(const uint8_t *row, int x, unsigned int bpp,
                           uint8_t swap)
{
    uint32_t value;

    switch (bpp) {
    case 1:
        return row[x ^ swap];
    case 2:
        value = lduw_le_p(row + ((x * 2) ^ (swap & 2)));
        return swap & 1 ? bswap16(value) : value;
    default:
        return ati_swap32(ldl_le_p(row + x * 4), swap ^ (swap >> 1));
    }
}

static void store_pixel(uint8_t *row, int x, unsigned int bpp, uint8_t swap,
                        uint32_t value)
{
    switch (bpp) {
    case 1:
        row[x ^ swap] = value;
        break;
    case 2:
        stw_le_p(row + ((x * 2) ^ (swap & 2)),
                 swap & 1 ? bswap16(value) : value);
        break;
    default:
        stl_le_p(row + x * 4, ati_swap32(value, swap ^ (swap >> 1)));
        break;
    }
}

/* A value of some bits as one of 8 bits */
static uint8_t expand(uint32_t value, int shift, int bits)
{
    value = extract32(value, shift, bits) << (8 - bits);
    for (int i = bits; i < 8; i *= 2) {
        value |= value >> i;
    }
    return value;
}

static uint8_t clamp_to_byte(int value)
{
    return MIN(MAX(value, 0), 255);
}

static void yuv_to_rgba(int y, int u, int v, uint8_t *rgba)
{
    y = 298 * (y - 16) + 128;
    u -= 128;
    v -= 128;
    rgba[0] = clamp_to_byte((y + 409 * v) >> 8);
    rgba[1] = clamp_to_byte((y - 100 * u - 208 * v) >> 8);
    rgba[2] = clamp_to_byte((y + 516 * u) >> 8);
    rgba[3] = 255;
}

static void unpack_pixel(ATIFormat format, uint32_t v, uint8_t *rgba)
{
    rgba[3] = 255;
    switch (format) {
    case ATI_FORMAT_ARGB1555:
        rgba[0] = expand(v, 10, 5);
        rgba[1] = expand(v, 5, 5);
        rgba[2] = expand(v, 0, 5);
        rgba[3] = v & 0x8000 ? 255 : 0;
        break;
    case ATI_FORMAT_RGB565:
        rgba[0] = expand(v, 11, 5);
        rgba[1] = expand(v, 5, 6);
        rgba[2] = expand(v, 0, 5);
        break;
    case ATI_FORMAT_ARGB4444:
        rgba[0] = expand(v, 8, 4);
        rgba[1] = expand(v, 4, 4);
        rgba[2] = expand(v, 0, 4);
        rgba[3] = expand(v, 12, 4);
        break;
    case ATI_FORMAT_ARGB8888:
        rgba[0] = v >> 16;
        rgba[1] = v >> 8;
        rgba[2] = v;
        rgba[3] = v >> 24;
        break;
    case ATI_FORMAT_RGBA8888:
        rgba[0] = v >> 24;
        rgba[1] = v >> 16;
        rgba[2] = v >> 8;
        rgba[3] = v;
        break;
    case ATI_FORMAT_RGB332:
        rgba[0] = expand(v, 5, 3);
        rgba[1] = expand(v, 2, 3);
        rgba[2] = expand(v, 0, 2);
        break;
    case ATI_FORMAT_I8:
        rgba[3] = v;
        /* fall through */
    case ATI_FORMAT_Y8:
        rgba[0] = rgba[1] = rgba[2] = v;
        break;
    case ATI_FORMAT_AI88:
        rgba[0] = rgba[1] = rgba[2] = v;
        rgba[3] = v >> 8;
        break;
    default:
        break;
    }
}

static uint32_t pack_pixel(ATIFormat format, const uint8_t *rgba)
{
    uint32_t r = rgba[0], g = rgba[1], b = rgba[2], a = rgba[3];

    switch (format) {
    case ATI_FORMAT_ARGB1555:
        return a >> 7 << 15 | r >> 3 << 10 | g >> 3 << 5 | b >> 3;
    case ATI_FORMAT_RGB565:
        return r >> 3 << 11 | g >> 2 << 5 | b >> 3;
    case ATI_FORMAT_ARGB4444:
        return a >> 4 << 12 | r >> 4 << 8 | g >> 4 << 4 | b >> 4;
    case ATI_FORMAT_ARGB8888:
        return a << 24 | r << 16 | g << 8 | b;
    case ATI_FORMAT_RGB332:
        return r >> 5 << 5 | g >> 5 << 2 | b >> 6;
    default:
        return r;
    }
}

static void unpack_row(ATIFormat format, uint8_t swap, const uint8_t *src,
                       uint8_t *rgba, int width)
{
    /* One loop for each format */
#define UNPACK_LOOP(f, bpp) \
    case f: \
        for (int x = 0; x < width; x++) { \
            unpack_pixel(f, load_pixel(src, x, bpp, swap), rgba + x * 4); \
        } \
        break;

    switch (format) {
    UNPACK_LOOP(ATI_FORMAT_ARGB1555, 2)
    UNPACK_LOOP(ATI_FORMAT_RGB565, 2)
    UNPACK_LOOP(ATI_FORMAT_ARGB4444, 2)
    UNPACK_LOOP(ATI_FORMAT_ARGB8888, 4)
    UNPACK_LOOP(ATI_FORMAT_RGBA8888, 4)
    UNPACK_LOOP(ATI_FORMAT_RGB332, 1)
    UNPACK_LOOP(ATI_FORMAT_I8, 1)
    UNPACK_LOOP(ATI_FORMAT_Y8, 1)
    UNPACK_LOOP(ATI_FORMAT_AI88, 2)
    case ATI_FORMAT_VYUY:
    case ATI_FORMAT_YVYU:
        /*
         * Two pixels have the same colour. The names have the order from the
         * most significant byte on. Rows have multiples of 16 bytes.
         */
        for (int x = 0; x < width; x++) {
            uint32_t v = load_pixel(src, x / 2, 4, swap);
            int y_shift = format == ATI_FORMAT_VYUY ? 0 : 8;

            yuv_to_rgba(extract32(v, y_shift + x % 2 * 16, 8),
                        extract32(v, 8 - y_shift, 8),
                        extract32(v, 24 - y_shift, 8), rgba + x * 4);
        }
        break;
    default:
        g_assert_not_reached();
    }
#undef UNPACK_LOOP
}

static void pack_row(ATIFormat format, uint8_t swap, const uint8_t *rgba,
                     uint8_t *dst, int width)
{
#define PACK_LOOP(f, bpp) \
    case f: \
        for (int x = 0; x < width; x++) { \
            store_pixel(dst, x, bpp, swap, pack_pixel(f, rgba + x * 4)); \
        } \
        break;

    switch (format) {
    PACK_LOOP(ATI_FORMAT_ARGB1555, 2)
    PACK_LOOP(ATI_FORMAT_RGB565, 2)
    PACK_LOOP(ATI_FORMAT_ARGB4444, 2)
    PACK_LOOP(ATI_FORMAT_ARGB8888, 4)
    PACK_LOOP(ATI_FORMAT_RGB332, 1)
    PACK_LOOP(ATI_FORMAT_Y8, 1)
    default:
        g_assert_not_reached();
    }
#undef PACK_LOOP
}

static uint8_t *get_pixels(ATIRenderer *r, size_t len)
{
    if (r->pixels_len < len) {
        g_free(r->pixels);
        r->pixels = g_malloc(len);
        r->pixels_len = len;
    }
    return r->pixels;
}

/*
 * Shaders: one program for everything. The three stages of the pixel pipeline,
 * fog and the alpha test are uniforms.
 */

static const char vertex_shader[] =
    "#version 300 es\n"
    "uniform vec2 u_size;\n"
    "uniform bool u_transformed;\n"
    "layout(location = 0) in vec4 a_pos;\n"     /* pixels, z, 1/w */
    "layout(location = 1) in vec4 a_diffuse;\n"
    "layout(location = 2) in vec4 a_specular;\n"
    "layout(location = 3) in vec3 a_tex0;\n"
    "layout(location = 4) in vec3 a_tex1;\n"
    "layout(location = 5) in vec3 a_tex2;\n"
    "layout(location = 6) in vec3 a_clip0;\n"
    "layout(location = 7) in vec3 a_clip1;\n"
    "out vec4 v_diffuse;\n"
    "out vec4 v_specular;\n"
    "flat out vec4 f_diffuse;\n"
    "flat out vec4 f_specular;\n"
    "out vec3 v_tex0;\n"
    "out vec3 v_tex1;\n"
    "out vec3 v_tex2;\n"
    "out vec3 v_clip0;\n"
    "out vec3 v_clip1;\n"
    "out float v_z;\n"
    "void main() {\n"
    "    float w = a_pos.w != 0.0 ? 1.0 / a_pos.w : 1.0;\n"
    "    float z = a_pos.z;\n"
    "    if (!u_transformed) {\n"
    "        w = w > 0.0 ? w : 1.0;\n"
    "        z = clamp(z, 0.0, 1.0);\n"
    "    }\n"
    "    gl_Position = vec4(a_pos.xy / u_size * 2.0 - 1.0, z * 2.0 - 1.0, 1.0)"
    " * w;\n"
    "    gl_PointSize = 1.0;\n"
    "    v_diffuse = f_diffuse = a_diffuse;\n"
    "    v_specular = f_specular = a_specular;\n"
    "    v_tex0 = a_tex0;\n"
    "    v_tex1 = a_tex1;\n"
    "    v_tex2 = a_tex2;\n"
    "    v_clip0 = a_clip0;\n"
    "    v_clip1 = a_clip1;\n"
    "    v_z = a_pos.z;\n"
    "}\n";

static const char fragment_shader[] =
    "#version 300 es\n"
    "precision highp float;\n"
    "precision highp int;\n"
    "uniform sampler2D u_texture0;\n"
    "uniform sampler2D u_texture1;\n"
    "uniform sampler2D u_texture2;\n"
    "uniform bool u_clip;\n"
    /* For each stage: three arguments and the bits to invert them */
    "uniform ivec4 u_color_args[3];\n"
    "uniform ivec4 u_alpha_args[3];\n"
    /* the operation and the scale as a shift */
    "uniform ivec2 u_color_op[3];\n"
    "uniform ivec2 u_alpha_op[3];\n"
    "uniform vec4 u_factor[3];\n"
    "uniform bvec3 u_stages;\n"
    "uniform bvec3 u_textures;\n"
    "uniform bvec3 u_opaque;\n"                 /* textures without alpha */
    "uniform vec3 u_alpha_mask;\n"              /* less than this is a hole */
    "uniform bool u_flat;\n"
    "uniform bool u_solid;\n"
    "uniform vec4 u_solid_color;\n"
    "uniform bool u_specular;\n"
    "uniform int u_alpha_func;\n"
    "uniform float u_alpha_ref;\n"
    "uniform int u_fog_source;\n"
    "uniform vec3 u_fog_color;\n"
    "in vec4 v_diffuse;\n"
    "in vec4 v_specular;\n"
    "flat in vec4 f_diffuse;\n"
    "flat in vec4 f_specular;\n"
    "in vec3 v_tex0;\n"
    "in vec3 v_tex1;\n"
    "in vec3 v_tex2;\n"
    "in vec3 v_clip0;\n"
    "in vec3 v_clip1;\n"
    "in float v_z;\n"
    "out vec4 o_color;\n"
    "vec4 current, diffuse, specular;\n"
    "vec4 texel[4];\n"
    "bool hole = false;\n"
    "vec3 color_arg(int arg, int stage) {\n"
    "    switch (arg) {\n"
    "    case 2: return current.rgb;\n"
    "    case 3: return current.aaa;\n"
    "    case 4: return diffuse.rgb;\n"
    "    case 5: return diffuse.aaa;\n"
    "    case 6: return specular.rgb;\n"
    "    case 7: return specular.aaa;\n"
    "    case 8: return u_factor[stage].rgb;\n"
    "    case 9: return u_factor[stage].aaa;\n"
    "    default: break;\n"
    "    }\n"
    "    if (arg >= 10 && arg < 18) {\n"
    "        vec4 t = texel[(arg - 10) / 2];\n"
    "        return (arg & 1) == 0 ? t.rgb : t.aaa;\n"
    "    }\n"
    "    return vec3(0.0);\n"
    "}\n"
    "float alpha_arg(int arg, int stage) {\n"
    "    switch (arg) {\n"
    "    case 1: return current.a;\n"
    "    case 2: return diffuse.a;\n"
    "    case 3: return specular.a;\n"
    "    case 4: return u_factor[stage].a;\n"
    "    default: break;\n"
    "    }\n"
    "    return arg >= 5 && arg < 9 ? texel[arg - 5].a : 0.0;\n"
    "}\n"
    "vec4 combine(int op, vec4 a, vec4 b, vec4 c) {\n"
    "    switch (op) {\n"
    "    case 0: return a * b + c;\n"
    "    case 1: return a * b - c;\n"
    "    case 2: return a * b + c - 0.5;\n"
    "    case 3: return mix(b, a, c);\n"
    "    default:\n"
    "        return vec4(clamp(4.0 * dot(a.rgb - 0.5, b.rgb - 0.5), 0.0, 1.0));\n"
    "    }\n"
    "}\n"
    "vec4 inverted(vec4 v, int color, int alpha, int bit) {\n"
    "    if ((color & bit) != 0) v.rgb = 1.0 - v.rgb;\n"
    "    if ((alpha & bit) != 0) v.a = 1.0 - v.a;\n"
    "    return v;\n"
    "}\n"
    "void run_stage(int i) {\n"
    "    ivec4 ca = u_color_args[i], aa = u_alpha_args[i];\n"
    "    vec4 a = vec4(color_arg(ca.x, i), alpha_arg(aa.x, i));\n"
    "    vec4 b = vec4(color_arg(ca.y, i), alpha_arg(aa.y, i));\n"
    "    vec4 c = vec4(color_arg(ca.z, i), alpha_arg(aa.z, i));\n"
    "    a = inverted(a, ca.w, aa.w, 1);\n"
    "    b = inverted(b, ca.w, aa.w, 2);\n"
    "    c = inverted(c, ca.w, aa.w, 4);\n"
    "    vec3 color = combine(u_color_op[i].x, a, b, c).rgb;\n"
    /* An alpha operation above 3 takes the dot product */
    "    float alpha = u_alpha_op[i].x > 3 ? color.r :\n"
    "                  combine(u_alpha_op[i].x, a, b, c).a;\n"
    "    current = clamp(vec4(color * float(1 << u_color_op[i].y),\n"
    "                         alpha * float(1 << u_alpha_op[i].y)), 0.0, 1.0);\n"
    "}\n"
    "vec4 sample_texture(sampler2D t, vec3 coord, bool opaque, float mask) {\n"
    "    vec4 v = texture(t, coord.z != 0.0 ? coord.xy / coord.z : coord.xy);\n"
    "    hole = hole || v.a < mask;\n"
    "    return opaque ? vec4(v.rgb, 1.0) : v;\n"
    "}\n"
    "bool alpha_test(float a) {\n"
    "    bool equal = abs(a - u_alpha_ref) < 0.5 / 255.0;\n"
    "    switch (u_alpha_func) {\n"
    "    case 0: return false;\n"
    "    case 1: return !equal && a < u_alpha_ref;\n"
    "    case 2: return equal || a < u_alpha_ref;\n"
    "    case 3: return equal;\n"
    "    case 4: return equal || a > u_alpha_ref;\n"
    "    case 5: return !equal && a > u_alpha_ref;\n"
    "    case 6: return !equal;\n"
    "    default: return true;\n"
    "    }\n"
    "}\n"
    "void main() {\n"
    /* Derivatives have to be calculated before any discard */
    "    texel[0] = texel[1] = texel[2] = texel[3] = vec4(0.0);\n"
    "    if (u_textures.x)\n"
    "        texel[0] = sample_texture(u_texture0, v_tex0, u_opaque.x,\n"
    "                                  u_alpha_mask.x);\n"
    "    if (u_textures.y)\n"
    "        texel[1] = sample_texture(u_texture1, v_tex1, u_opaque.y,\n"
    "                                  u_alpha_mask.y);\n"
    "    if (u_textures.z)\n"
    "        texel[2] = sample_texture(u_texture2, v_tex2, u_opaque.z,\n"
    "                                  u_alpha_mask.z);\n"
    "    if (hole || (u_clip && (any(lessThan(v_clip0, vec3(0.0))) ||\n"
    "                            any(lessThan(v_clip1, vec3(0.0))))))\n"
    "        discard;\n"
    "    diffuse = u_solid ? u_solid_color : u_flat ? f_diffuse : v_diffuse;\n"
    "    specular = u_flat ? f_specular : v_specular;\n"
    "    current = diffuse;\n"
    "    for (int i = 0; i < 3; i++)\n"
    "        if (u_stages[i])\n"
    "            run_stage(i);\n"
    "    if (u_specular)\n"
    "        current.rgb = clamp(current.rgb + specular.rgb, 0.0, 1.0);\n"
    "    if (!alpha_test(current.a))\n"
    "        discard;\n"
    "    if (u_fog_source >= 0) {\n"
    "        float f = u_fog_source == 0 ? specular.a :\n"
    "                  u_fog_source == 1 ? 1.0 - v_z : diffuse.a;\n"
    "        current.rgb = mix(u_fog_color, current.rgb, clamp(f, 0.0, 1.0));\n"
    "    }\n"
    "    o_color = current;\n"
    "}\n";

static GLuint compile_shader(GLenum type, const char *source, Error **errp)
{
    GLuint shader = glCreateShader(type);
    GLint ok = 0;

    glShaderSource(shader, 1, &source, NULL);
    glCompileShader(shader);
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024] = "";

        glGetShaderInfoLog(shader, sizeof(log), NULL, log);
        error_setg(errp, "cannot compile a shader: %s", log);
        glDeleteShader(shader);
        return 0;
    }
    return shader;
}

static bool create_program(ATIRenderer *r, Error **errp)
{
    static const struct {
        int size;
        size_t offset;
    } attributes[] = {
        { 4, offsetof(ATIVertex, pos) },
        { 4, offsetof(ATIVertex, diffuse) },
        { 4, offsetof(ATIVertex, specular) },
        { 3, offsetof(ATIVertex, tex[0]) },
        { 3, offsetof(ATIVertex, tex[1]) },
        { 3, offsetof(ATIVertex, tex[2]) },
        { 3, offsetof(ATIVertex, clip[0]) },
        { 3, offsetof(ATIVertex, clip[3]) },
    };
    GLuint vertex, fragment;
    GLint ok = 0;

    vertex = compile_shader(GL_VERTEX_SHADER, vertex_shader, errp);
    if (!vertex) {
        return false;
    }
    fragment = compile_shader(GL_FRAGMENT_SHADER, fragment_shader, errp);
    if (!fragment) {
        return false;
    }
    r->program = glCreateProgram();
    glAttachShader(r->program, vertex);
    glAttachShader(r->program, fragment);
    glLinkProgram(r->program);
    glDeleteShader(vertex);
    glDeleteShader(fragment);
    glGetProgramiv(r->program, GL_LINK_STATUS, &ok);
    if (!ok) {
        error_setg(errp, "cannot link the shaders");
        return false;
    }

    glUseProgram(r->program);
#define UNIFORM(name) (r->name = glGetUniformLocation(r->program, #name))
    UNIFORM(u_size);
    UNIFORM(u_transformed);
    UNIFORM(u_clip);
    UNIFORM(u_color_args);
    UNIFORM(u_color_op);
    UNIFORM(u_alpha_args);
    UNIFORM(u_alpha_op);
    UNIFORM(u_factor);
    UNIFORM(u_stages);
    UNIFORM(u_textures);
    UNIFORM(u_opaque);
    UNIFORM(u_alpha_mask);
    UNIFORM(u_flat);
    UNIFORM(u_solid);
    UNIFORM(u_solid_color);
    UNIFORM(u_specular);
    UNIFORM(u_alpha_func);
    UNIFORM(u_alpha_ref);
    UNIFORM(u_fog_source);
    UNIFORM(u_fog_color);
#undef UNIFORM
    glUniform1i(glGetUniformLocation(r->program, "u_texture0"), 0);
    glUniform1i(glGetUniformLocation(r->program, "u_texture1"), 1);
    glUniform1i(glGetUniformLocation(r->program, "u_texture2"), 2);

    glGenVertexArrays(1, &r->vertex_array);
    glBindVertexArray(r->vertex_array);
    glGenBuffers(1, &r->vertex_buffer);
    glBindBuffer(GL_ARRAY_BUFFER, r->vertex_buffer);
    for (int i = 0; i < ARRAY_SIZE(attributes); i++) {
        glVertexAttribPointer(i, attributes[i].size, GL_FLOAT, GL_FALSE,
                              sizeof(ATIVertex),
                              (const void *)attributes[i].offset);
        glEnableVertexAttribArray(i);
    }
    glGenTextures(1, &r->no_texture);
    glBindTexture(GL_TEXTURE_2D, r->no_texture);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, 1, 1);

    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glEnable(GL_SCISSOR_TEST);
    glDisable(GL_DITHER);
    return true;
}

/*
 * Buffers. A target always has the full height, the guest does not say how much
 * of it there is.
 */

static void bind_target(ATIRenderer *r, GLTarget *t)
{
    glBindFramebuffer(GL_FRAMEBUFFER, t->framebuffer);
}

static void bind_depth(ATIRenderer *r, GLTarget *t, uint32_t addr)
{
    GLDepth *d = NULL, *oldest = &r->depth[0];
    bool is_new = false;

    /* The same memory can be used with more than one colour buffer */
    for (int i = 0; i < DEPTH_BUFFERS; i++) {
        if (r->depth[i].width == t->width && r->depth[i].addr == addr) {
            d = &r->depth[i];
        }
        if (r->depth[i].last_use < oldest->last_use) {
            oldest = &r->depth[i];
        }
    }
    if (!d) {
        d = oldest;
        for (int i = 0; i < ATI_3D_TARGETS; i++) {
            if (r->target[i].depth == d - r->depth) {
                r->target[i].depth = -1;
            }
        }
        glDeleteRenderbuffers(1, &d->renderbuffer);
        glGenRenderbuffers(1, &d->renderbuffer);
        glBindRenderbuffer(GL_RENDERBUFFER, d->renderbuffer);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, t->width,
                              ATI_3D_MAX_SIZE);
        d->addr = addr;
        d->width = t->width;
        is_new = true;
    }
    d->last_use = ++r->use_count;
    if (t->depth != d - r->depth) {
        t->depth = d - r->depth;
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT,
                                  GL_RENDERBUFFER, d->renderbuffer);
    }
    if (is_new) {
        glScissor(0, 0, t->width, ATI_3D_MAX_SIZE);
        glDepthMask(GL_TRUE);
        glStencilMask(0xff);
        glClearDepthf(1.0f);
        glClearStencil(0);
        glClear(GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    }
}

static void run_upload(ATIRenderer *r, GLTarget *t, const ATIImage *image,
                       const uint8_t *data)
{
    uint8_t *pixels = get_pixels(r, (size_t)image->width * image->height * 4);

    if (!t->texture || t->width != image->width) {
        glDeleteFramebuffers(1, &t->framebuffer);
        glDeleteTextures(1, &t->texture);
        glActiveTexture(GL_TEXTURE0);
        glGenTextures(1, &t->texture);
        glBindTexture(GL_TEXTURE_2D, t->texture);
        glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, image->width,
                       ATI_3D_MAX_SIZE);
        glGenFramebuffers(1, &t->framebuffer);
        glBindFramebuffer(GL_FRAMEBUFFER, t->framebuffer);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                               GL_TEXTURE_2D, t->texture, 0);
        t->width = image->width;
        t->depth = -1;
    }
    t->image = *image;
    for (int y = 0; y < image->height; y++) {
        unpack_row(image->format, image->swap,
                   data + (size_t)y * image->pitch,
                   pixels + (size_t)y * image->width * 4, image->width);
    }
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, t->texture);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, image->width, image->height,
                    GL_RGBA, GL_UNSIGNED_BYTE, pixels);
}

static void run_read(ATIRenderer *r, GLTarget *t, ATIFrame *frame)
{
    const ATIImage *image = &t->image;
    uint8_t *pixels = get_pixels(r, (size_t)image->width * frame->rows * 4);

    bind_target(r, t);
    glReadPixels(0, frame->row, image->width, frame->rows, GL_RGBA,
                 GL_UNSIGNED_BYTE, pixels);
    for (int y = 0; y < frame->rows; y++) {
        pack_row(image->format, image->swap,
                 pixels + (size_t)y * image->width * 4,
                 frame->data + (size_t)y * image->pitch, image->width);
    }
}

static void run_fill(ATIRenderer *r, GLTarget *t, const ATICommand *c)
{
    uint8_t vram[4], rgba[4];

    /* The pixel has the byte order of the VRAM. Put it where it is loaded. */
    stl_he_p(vram, ati_format_bpp(t->image.format) == 2 ?
                   (c->fill.pixel & 0xffff) * 0x10001 : c->fill.pixel);
    if (ati_format_bpp(t->image.format) == 1) {
        memset(vram, c->fill.pixel, sizeof(vram));
    }
    unpack_row(t->image.format, t->image.swap, vram, rgba, 1);

    bind_target(r, t);
    glScissor(c->fill.x, c->fill.y, c->fill.width, c->fill.height);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glClearColor(rgba[0] / 255.0f, rgba[1] / 255.0f, rgba[2] / 255.0f,
                 rgba[3] / 255.0f);
    glClear(GL_COLOR_BUFFER_BIT);
}

static void run_clear_depth(ATIRenderer *r, GLTarget *t, const ATICommand *c)
{
    GLbitfield bits = GL_DEPTH_BUFFER_BIT;

    bind_target(r, t);
    bind_depth(r, t, c->clear.addr);
    glScissor(0, c->clear.y, t->width, c->clear.height);
    glDepthMask(GL_TRUE);
    glClearDepthf(c->clear.depth);
    if (c->clear.stencil >= 0) {
        glStencilMask(0xff);
        glClearStencil(c->clear.stencil);
        bits |= GL_STENCIL_BUFFER_BIT;
    }
    glClear(bits);
}

/*
 * Textures
 */

static void run_texture(ATIRenderer *r, int number, const ATITexture *t,
                        const uint8_t *data)
{
    GLuint *texture = &r->textures[number];

    glDeleteTextures(1, texture);
    glGenTextures(1, texture);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, *texture);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, t->levels - 1);
    for (int i = 0; i < t->levels; i++) {
        int width = t->level[i].width;
        int height = t->level[i].height;
        uint8_t *pixels = get_pixels(r, (size_t)width * height * 4);

        for (int y = 0; y < height; y++) {
            unpack_row(t->format, t->swap,
                       data + t->level[i].offset +
                       (size_t)y * t->level[i].pitch,
                       pixels + (size_t)y * width * 4, width);
        }
        glTexImage2D(GL_TEXTURE_2D, i, GL_RGBA8, width, height, 0, GL_RGBA,
                     GL_UNSIGNED_BYTE, pixels);
    }
}

static GLint wrap_mode(uint32_t txfilter, int shift)
{
    switch (extract32(txfilter, shift, 3)) {
    case 0:
        return GL_REPEAT;
    case 1:
        return GL_MIRRORED_REPEAT;
    default:
        return GL_CLAMP_TO_EDGE;
    }
}

static void bind_texture(ATIRenderer *r, int unit, int number,
                         uint32_t txfilter)
{
    static const GLint min_filters[16] = {
        [0] = GL_NEAREST,
        [1] = GL_LINEAR,
        [2] = GL_NEAREST_MIPMAP_NEAREST,
        [3] = GL_NEAREST_MIPMAP_LINEAR,
        [6] = GL_LINEAR_MIPMAP_NEAREST,
        [7] = GL_LINEAR_MIPMAP_LINEAR,
        /* anisotropic */
        [8] = GL_NEAREST,
        [9] = GL_LINEAR,
        [10] = GL_NEAREST_MIPMAP_NEAREST,
        [11] = GL_NEAREST_MIPMAP_LINEAR,
    };
    GLint min_filter = min_filters[extract32(txfilter, 1, 4)];

    glActiveTexture(GL_TEXTURE0 + unit);
    glBindTexture(GL_TEXTURE_2D, r->textures[number]);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER,
                    min_filter ? min_filter : GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER,
                    txfilter & 1 ? GL_LINEAR : GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, wrap_mode(txfilter, 23));
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wrap_mode(txfilter, 27));
}

/*
 * Drawing
 */

static void set_enabled(GLenum capability, bool enabled)
{
    if (enabled) {
        glEnable(capability);
    } else {
        glDisable(capability);
    }
}

static GLenum compare_func(uint32_t func)
{
    static const GLenum funcs[8] = {
        GL_NEVER, GL_LESS, GL_LEQUAL, GL_EQUAL, GL_GEQUAL, GL_GREATER,
        GL_NOTEQUAL, GL_ALWAYS,
    };

    return funcs[func & 7];
}

static GLenum stencil_op(uint32_t op)
{
    static const GLenum ops[8] = {
        GL_KEEP, GL_ZERO, GL_REPLACE, GL_INCR, GL_DECR, GL_INVERT,
        GL_INCR_WRAP, GL_DECR_WRAP,
    };

    return ops[op & 7];
}

static GLenum blend_factor(uint32_t factor)
{
    switch (factor & 63) {
    case 32:
        return GL_ZERO;
    case 34:
        return GL_SRC_COLOR;
    case 35:
        return GL_ONE_MINUS_SRC_COLOR;
    case 36:
        return GL_DST_COLOR;
    case 37:
        return GL_ONE_MINUS_DST_COLOR;
    case 38:
        return GL_SRC_ALPHA;
    case 39:
        return GL_ONE_MINUS_SRC_ALPHA;
    case 40:
        return GL_DST_ALPHA;
    case 41:
        return GL_ONE_MINUS_DST_ALPHA;
    case 42:
        return GL_SRC_ALPHA_SATURATE;
    default:
        return GL_ONE;
    }
}

/*
 * GL can only mask whole channels. Mac OS clears the depth buffer with a mask
 * of 0, other masks are not known to be used.
 */
static void set_color_mask(const ATIDrawState *st, ATIFormat format)
{
    uint8_t set[4];
    uint32_t mask = st->rb3d_planemask;

    /* The operation 10 leaves the destination as it is, 12 is a copy */
    if ((st->rb3d_cntl & BIT(6)) &&
        extract32(st->rb3d_ropcntl, 8, 4) == 10) {
        mask = 0;
    }
    if (ati_format_bpp(format) == 2) {
        mask &= 0xffff;
    } else if (ati_format_bpp(format) == 1) {
        mask &= 0xff;
    }
    unpack_pixel(format, mask, set);
    if (format == ATI_FORMAT_RGB565 || format == ATI_FORMAT_RGB332 ||
        format == ATI_FORMAT_Y8) {
        set[3] = 0;             /* it always reads as 1 */
    }
    glColorMask(set[0] != 0, set[1] != 0, set[2] != 0, set[3] != 0);
}

static void set_depth_stencil(ATIRenderer *r, GLTarget *t,
                              const ATIDrawState *st)
{
    uint32_t zs = st->rb3d_zstencilcntl;
    uint32_t ref = st->rb3d_stencilrefmask;
    bool has_depth = st->rb3d_cntl & BIT(8);
    /* The format 0 has 16 bits of depth and no stencil */
    bool has_stencil = (st->rb3d_cntl & BIT(7)) && (zs & 15);

    if (has_depth || has_stencil) {
        bind_depth(r, t, st->depth_addr);
    }
    if (has_depth) {
        glDepthFunc(compare_func(zs >> 4));
        glDepthMask(zs & BIT(30) ? GL_TRUE : GL_FALSE);
    }
    if (has_stencil) {
        glStencilFunc(compare_func(zs >> 12), ref & 0xff,
                      extract32(ref, 16, 8));
        glStencilMask(extract32(ref, 24, 8));
        glStencilOp(stencil_op(zs >> 16), stencil_op(zs >> 24),
                    stencil_op(zs >> 20));
    }
    set_enabled(GL_DEPTH_TEST, has_depth);
    set_enabled(GL_STENCIL_TEST, has_stencil);
}

static void set_culling(const ATIDrawState *st)
{
    bool cull_back = extract32(st->se_cntl, 1, 2) != 3;
    bool cull_front = extract32(st->se_cntl, 3, 2) != 3;

    set_enabled(GL_CULL_FACE, cull_back || cull_front);
    glCullFace(cull_back && cull_front ? GL_FRONT_AND_BACK :
               cull_back ? GL_BACK : GL_FRONT);
    /* The first row of the target is at the top for the guest */
    glFrontFace(st->se_cntl & 1 ? GL_CW : GL_CCW);
}

static void unpack_float(uint32_t argb, float *rgba)
{
    rgba[0] = extract32(argb, 16, 8) / 255.0f;
    rgba[1] = extract32(argb, 8, 8) / 255.0f;
    rgba[2] = extract32(argb, 0, 8) / 255.0f;
    rgba[3] = extract32(argb, 24, 8) / 255.0f;
}

/*
 * With ALPHA_MASK_ENABLE a texel with an alpha of 0 is a hole. A filter mixes
 * it with its neighbours: what is less than half of the lowest alpha which the
 * format has is one, too.
 */
static float alpha_mask(uint32_t txformat)
{
    if (!(txformat & BIT(28))) {
        return 0.0f;
    }
    switch (txformat & 31) {
    case 3: /* ARGB1555 */
        return 0.5f;
    case 5: /* ARGB4444 */
        return 0.5f / 15;
    default:
        return 0.5f / 255;
    }
}

static void set_pixel_pipeline(ATIRenderer *r, const ATIDrawState *st)
{
    GLint color_args[3][4], alpha_args[3][4], color_op[3][2], alpha_op[3][2];
    GLint textures[3], opaque[3];
    GLfloat factor[3][4], mask[3], color[4];
    unsigned int shade = extract32(st->se_cntl, 8, 2);
    int fog_source = -1;

    for (int i = 0; i < ATI_3D_UNITS; i++) {
        uint32_t cblend = st->unit[i].cblend;
        uint32_t ablend = st->unit[i].ablend;

        for (int j = 0; j < 3; j++) {
            color_args[i][j] = extract32(cblend, j * 5, 5);
            alpha_args[i][j] = extract32(ablend, j * 4, 4);
        }
        color_args[i][3] = extract32(cblend, 15, 3);
        alpha_args[i][3] = extract32(ablend, 15, 3);
        color_op[i][0] = extract32(cblend, 18, 3);
        alpha_op[i][0] = extract32(ablend, 18, 3);
        color_op[i][1] = extract32(cblend, 21, 2);
        alpha_op[i][1] = extract32(ablend, 21, 2);
        unpack_float(st->unit[i].tfactor, factor[i]);

        textures[i] = st->unit[i].enabled;
        opaque[i] = !(st->unit[i].txformat & BIT(6));
        mask[i] = alpha_mask(st->unit[i].txformat);
        if (textures[i]) {
            bind_texture(r, i, st->unit[i].texture, st->unit[i].txfilter);
        } else {
            glActiveTexture(GL_TEXTURE0 + i);
            glBindTexture(GL_TEXTURE_2D, r->no_texture);
        }
    }
    glUniform4iv(r->u_color_args, 3, color_args[0]);
    glUniform4iv(r->u_alpha_args, 3, alpha_args[0]);
    glUniform2iv(r->u_color_op, 3, color_op[0]);
    glUniform2iv(r->u_alpha_op, 3, alpha_op[0]);
    glUniform4fv(r->u_factor, 3, factor[0]);
    glUniform3iv(r->u_textures, 1, textures);
    glUniform3iv(r->u_opaque, 1, opaque);
    glUniform3fv(r->u_alpha_mask, 1, mask);
    glUniform3i(r->u_stages, !!(st->pp_cntl & BIT(12)),
                !!(st->pp_cntl & BIT(13)), !!(st->pp_cntl & BIT(14)));

    glUniform1i(r->u_solid, shade == 0);
    glUniform1i(r->u_flat, shade == 1);
    unpack_float(st->re_solid_color, color);
    glUniform4fv(r->u_solid_color, 1, color);
    glUniform1i(r->u_specular, !!(st->pp_cntl & BIT(21)));

    glUniform1i(r->u_alpha_func, st->pp_cntl & BIT(23) ?
                                 extract32(st->pp_misc, 8, 3) : 7);
    glUniform1f(r->u_alpha_ref, (st->pp_misc & 0xff) / 255.0f);

    if (st->pp_cntl & BIT(22)) {
        fog_source = st->pp_fog_color & BIT(24) ? 1 :
                     extract32(st->pp_fog_color, 25, 2) == 2 ? 2 : 0;
    }
    glUniform1i(r->u_fog_source, fog_source);
    unpack_float(st->pp_fog_color, color);
    glUniform3fv(r->u_fog_color, 1, color);
}

static void run_draw(ATIRenderer *r, GLTarget *t, const ATICommand *c)
{
    static const GLenum primitives[] = {
        [ATI_PRIM_POINTS] = GL_POINTS,
        [ATI_PRIM_LINES] = GL_LINES,
        [ATI_PRIM_LINE_STRIP] = GL_LINE_STRIP,
        [ATI_PRIM_LINE_LOOP] = GL_LINE_LOOP,
        [ATI_PRIM_TRIANGLES] = GL_TRIANGLES,
        [ATI_PRIM_TRIANGLE_STRIP] = GL_TRIANGLE_STRIP,
        [ATI_PRIM_TRIANGLE_FAN] = GL_TRIANGLE_FAN,
    };
    const ATIDrawState *st = &c->draw.state;
    int left = extract32(st->re_top_left, 0, 11);
    int top = extract32(st->re_top_left, 16, 11);
    int right = extract32(st->re_width_height, 0, 11);
    int bottom = extract32(st->re_width_height, 16, 11);
    uint32_t blend = st->rb3d_blendcntl;

    bind_target(r, t);
    glViewport(0, 0, t->width, ATI_3D_MAX_SIZE);
    glUniform2f(r->u_size, t->width, ATI_3D_MAX_SIZE);
    glUniform1i(r->u_transformed, st->is_transformed);
    glUniform1i(r->u_clip, st->has_clip_planes);

    set_depth_stencil(r, t, st);
    glScissor(left, top, MAX(right - left + 1, 0), MAX(bottom - top + 1, 0));
    set_color_mask(st, t->image.format);
    set_culling(st);
    set_pixel_pipeline(r, st);

    set_enabled(GL_BLEND, st->rb3d_cntl & BIT(0));
    glBlendFunc(blend_factor(blend >> 16), blend_factor(blend >> 24));
    glBlendEquation(blend & BIT(13) ? GL_FUNC_SUBTRACT : GL_FUNC_ADD);

    set_enabled(GL_POLYGON_OFFSET_FILL, st->se_cntl & BIT(18));
    glPolygonOffset(st->zbias_factor, st->zbias_constant);

    glBufferData(GL_ARRAY_BUFFER, c->draw.vertices * sizeof(ATIVertex),
                 c->data, GL_STREAM_DRAW);
    glDrawArrays(primitives[c->draw.primitive], 0, c->draw.vertices);
}

/*
 * Thread
 */

static bool create_context(ATIRenderer *r, Error **errp)
{
    static const EGLint config_attributes[] = {
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_SURFACE_TYPE, 0, EGL_NONE
    };
    static const EGLint attributes[] = {
        EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE
    };
    EGLConfig config;
    EGLint configs = 0;

    if (!epoxy_has_egl()) {
        error_setg(errp, "there is no EGL library");
        return false;
    }
    r->display = EGL_NO_DISPLAY;
#ifdef EGL_PLATFORM_SURFACELESS_MESA
    if (epoxy_has_egl_extension(NULL, "EGL_MESA_platform_surfaceless")) {
        r->display = eglGetPlatformDisplayEXT(EGL_PLATFORM_SURFACELESS_MESA,
                                              NULL, NULL);
    }
#endif
    if (r->display == EGL_NO_DISPLAY) {
        r->display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    }
    if (r->display == EGL_NO_DISPLAY ||
        !eglInitialize(r->display, NULL, NULL)) {
        error_setg(errp, "no EGL display");
        return false;
    }
    if (!epoxy_has_egl_extension(r->display, "EGL_KHR_surfaceless_context")) {
        error_setg(errp, "EGL needs a surface for a context");
        return false;
    }
    if (!eglBindAPI(EGL_OPENGL_ES_API) ||
        !eglChooseConfig(r->display, config_attributes, &config, 1,
                         &configs) || !configs) {
        error_setg(errp, "EGL does not support OpenGL ES 3.0");
        return false;
    }
    r->context = eglCreateContext(r->display, config, EGL_NO_CONTEXT,
                                  attributes);
    if (r->context == EGL_NO_CONTEXT) {
        error_setg(errp, "no context for OpenGL ES 3.0");
        return false;
    }
    if (!eglMakeCurrent(r->display, EGL_NO_SURFACE, EGL_NO_SURFACE,
                        r->context)) {
        error_setg(errp, "cannot use the context for OpenGL ES");
        return false;
    }
    return create_program(r, errp);
}

/* Everything in it goes with the context */
static void destroy_context(ATIRenderer *r)
{
    if (r->context != EGL_NO_CONTEXT) {
        eglMakeCurrent(r->display, EGL_NO_SURFACE, EGL_NO_SURFACE,
                       EGL_NO_CONTEXT);
        eglDestroyContext(r->display, r->context);
    }
    eglReleaseThread();
    g_free(r->pixels);
}

static void run_command(ATIRenderer *r, ATICommand *c)
{
    GLTarget *t = &r->target[c->target];

    switch (c->type) {
    case CMD_UPLOAD:
        run_upload(r, t, &c->image, c->data);
        break;
    case CMD_TEXTURE:
        run_texture(r, c->texture.number, &c->texture.info, c->data);
        break;
    case CMD_DROP_TEXTURES:
        glDeleteTextures(ATI_3D_TEXTURES, r->textures);
        memset(r->textures, 0, sizeof(r->textures));
        break;
    case CMD_DRAW:
        run_draw(r, t, c);
        break;
    case CMD_FILL:
        run_fill(r, t, c);
        break;
    case CMD_CLEAR_DEPTH:
        run_clear_depth(r, t, c);
        break;
    case CMD_READ:
        run_read(r, t, c->frame);
        break;
    case CMD_QUIT:
        break;
    }
}

static void *renderer_thread(void *opaque)
{
    ATIRenderer *r = opaque;
    Error *err = NULL;
    bool ok = create_context(r, &err);
    bool quit = !ok;

    qemu_mutex_lock(&r->lock);
    r->is_ready = true;
    r->err = err;
    qemu_cond_broadcast(&r->done);
    while (!quit) {
        ATICommand *c = QSIMPLEQ_FIRST(&r->queue);

        if (!c) {
            qemu_cond_wait(&r->wake, &r->lock);
            continue;
        }
        qemu_mutex_unlock(&r->lock);
        run_command(r, c);
        quit = c->type == CMD_QUIT;
        qemu_mutex_lock(&r->lock);

        QSIMPLEQ_REMOVE_HEAD(&r->queue, next);
        r->queue_commands--;
        r->queue_bytes -= c->len;
        if (c->type == CMD_READ) {
            c->frame->done = true;
        }
        qemu_cond_broadcast(&r->done);
        g_free(c->data);
        g_free(c);
    }
    qemu_mutex_unlock(&r->lock);
    destroy_context(r);
    return NULL;
}

static void push_locked(ATIRenderer *r, ATICommand *c)
{
    QSIMPLEQ_INSERT_TAIL(&r->queue, c, next);
    r->queue_commands++;
    r->queue_bytes += c->len;
    qemu_cond_signal(&r->wake);
}

static void push(ATIRenderer *r, ATICommand *c)
{
    QEMU_LOCK_GUARD(&r->lock);
    push_locked(r, c);
}

static ATICommand *new_command(ATICommandType type, int target)
{
    ATICommand *c = g_new0(ATICommand, 1);

    c->type = type;
    c->target = target;
    return c;
}

void ati_gl_upload(ATIRenderer *r, int target, const ATIImage *image,
                   uint8_t *data)
{
    ATICommand *c = new_command(CMD_UPLOAD, target);

    c->image = *image;
    c->data = data;
    c->len = (size_t)image->pitch * image->height;
    push(r, c);
}

void ati_gl_texture(ATIRenderer *r, int texture, const ATITexture *t,
                    uint8_t *data)
{
    ATICommand *c = new_command(CMD_TEXTURE, 0);

    c->texture.number = texture;
    c->texture.info = *t;
    c->data = data;
    c->len = MAX(t->len, t->host_len);
    push(r, c);
}

void ati_gl_drop_textures(ATIRenderer *r)
{
    push(r, new_command(CMD_DROP_TEXTURES, 0));
}

/*
 * Mac OS 9 draws thousands of triangles one by one. Add them to the draw before
 * if they are drawn in the same way, unless the thread can have started it.
 */
static bool append_draw(ATIRenderer *r, const ATICommand *draw)
{
    ATICommand *c = QSIMPLEQ_LAST(&r->queue, ATICommand, next);
    size_t used, len = draw->draw.vertices * sizeof(ATIVertex);

    if (!c || c == QSIMPLEQ_FIRST(&r->queue) || c->type != CMD_DRAW ||
        c->target != draw->target ||
        c->draw.primitive != draw->draw.primitive ||
        memcmp(&c->draw.state, &draw->draw.state, sizeof(c->draw.state))) {
        return false;
    }
    used = c->draw.vertices * sizeof(ATIVertex);
    if (used + len > DRAW_BYTES_MAX) {
        return false;
    }
    if (used + len > c->len) {
        r->queue_bytes -= c->len;
        c->len = MIN(2 * (used + len), DRAW_BYTES_MAX);
        r->queue_bytes += c->len;
        c->data = g_realloc(c->data, c->len);
    }
    memcpy(c->data + used, draw->data, len);
    c->draw.vertices += draw->draw.vertices;
    return true;
}

void ati_gl_draw(ATIRenderer *r, int target, const ATIDrawState *state,
                 ATIPrimitive primitive, ATIVertex *vertices, unsigned int n)
{
    ATICommand *c = new_command(CMD_DRAW, target);
    bool is_list = true;

    c->draw.state = *state;
    c->draw.primitive = primitive;
    c->data = (uint8_t *)vertices;
    c->len = n * sizeof(ATIVertex);
    /* What is left of an incomplete one must not become a part of the next */
    switch (primitive) {
    case ATI_PRIM_POINTS:
        break;
    case ATI_PRIM_LINES:
        n -= n % 2;
        break;
    case ATI_PRIM_TRIANGLES:
        n -= n % 3;
        break;
    default:
        is_list = false;
        break;
    }
    c->draw.vertices = n;

    WITH_QEMU_LOCK_GUARD(&r->lock) {
        if (!is_list || !append_draw(r, c)) {
            push_locked(r, c);
            return;
        }
    }
    g_free(c->data);
    g_free(c);
}

void ati_gl_fill(ATIRenderer *r, int target, int x, int y, int width,
                 int height, uint32_t pixel)
{
    ATICommand *c = new_command(CMD_FILL, target);

    c->fill.x = x;
    c->fill.y = y;
    c->fill.width = width;
    c->fill.height = height;
    c->fill.pixel = pixel;
    push(r, c);
}

void ati_gl_clear_depth(ATIRenderer *r, int target, uint32_t depth_addr,
                        float depth, int stencil, int y, int height)
{
    ATICommand *c = new_command(CMD_CLEAR_DEPTH, target);

    c->clear.addr = depth_addr;
    c->clear.depth = depth;
    c->clear.stencil = stencil;
    c->clear.y = y;
    c->clear.height = height;
    push(r, c);
}

ATIFrame *ati_gl_read(ATIRenderer *r, int target, const ATIImage *image,
                      unsigned int row, unsigned int rows)
{
    ATICommand *c = new_command(CMD_READ, target);
    ATIFrame *frame = g_new0(ATIFrame, 1);

    frame->row = row;
    frame->rows = rows;
    frame->len = (size_t)image->pitch * rows;
    frame->data = g_malloc(frame->len);
    c->frame = frame;
    push(r, c);
    return frame;
}

void ati_gl_free_frame(ATIFrame *frame)
{
    g_free(frame->data);
    g_free(frame);
}

/* With the lock */
static bool must_wait(ATIRenderer *r, const ATIFrame *frame)
{
    if (frame) {
        return !frame->done;
    }
    return r->queue_commands > QUEUE_COMMANDS_MAX ||
           r->queue_bytes > QUEUE_BYTES_MAX;
}

bool ati_gl_must_wait(ATIRenderer *r, const ATIFrame *frame)
{
    QEMU_LOCK_GUARD(&r->lock);
    return must_wait(r, frame);
}

void ati_gl_wait(ATIRenderer *r, const ATIFrame *frame)
{
    QEMU_LOCK_GUARD(&r->lock);
    while (must_wait(r, frame)) {
        qemu_cond_wait(&r->done, &r->lock);
    }
}

bool ati_gl_is_idle(ATIRenderer *r)
{
    QEMU_LOCK_GUARD(&r->lock);
    return !r->queue_commands;
}

ATIRenderer *ati_gl_new(Error **errp)
{
    ATIRenderer *r = g_new0(ATIRenderer, 1);
    Error *err;

    qemu_mutex_init(&r->lock);
    qemu_cond_init(&r->wake);
    qemu_cond_init(&r->done);
    QSIMPLEQ_INIT(&r->queue);
    r->context = EGL_NO_CONTEXT;
    qemu_thread_create(&r->thread, "ati-gl", renderer_thread, r,
                       QEMU_THREAD_JOINABLE);
    WITH_QEMU_LOCK_GUARD(&r->lock) {
        while (!r->is_ready) {
            qemu_cond_wait(&r->done, &r->lock);
        }
        err = r->err;
    }
    if (err) {
        error_propagate(errp, err);
        qemu_thread_join(&r->thread);
        g_free(r);
        return NULL;
    }
    return r;
}

void ati_gl_free(ATIRenderer *r)
{
    push(r, new_command(CMD_QUIT, 0));
    qemu_thread_join(&r->thread);
    qemu_cond_destroy(&r->done);
    qemu_cond_destroy(&r->wake);
    qemu_mutex_destroy(&r->lock);
    g_free(r);
}
