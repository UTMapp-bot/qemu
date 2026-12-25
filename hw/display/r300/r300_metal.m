/*
 * ATI R300 renderer for Apple GPUs
 *
 * The guest's video memory is one shared Metal buffer. Render targets, the
 * depth buffer and most textures are linear textures that look at that
 * buffer, so there are no copies to keep coherent: a draw is finished when
 * the GPU has stored its tiles, and the CPU, the 2D engine and the display
 * then see the pixels in place. That takes a GPU that can render to linear
 * textures and read the old pixel in the fragment function, which all of
 * Apple's can and the Intel and AMD GPUs of older Macs cannot.
 *
 * Everything runs on the thread that calls draw() and finish(), except for
 * scanout_texture().
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#import <Metal/Metal.h>
#include "qemu/bswap.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "qemu/units.h"
#include "r300.h"

#define ARENA_CHUNK         (4 * MiB)
#define ARENA_MAX           (192 * MiB)     /* then wait for the GPU */
#define ARENA_KEEP          (32 * MiB)      /* between batches */
#define BATCH_DRAWS         256             /* then start the GPU */
#define MAX_LIBRARIES       512
#define MAX_PIPELINES       1024
#define MAX_SAMPLERS        256
#define MAX_VIEWS           1024
#define MAX_COPIES          1024
#define MAX_COPY_BYTES      (512 * MiB)
#define MAX_PENDING         32

typedef struct Range {
    uint64_t lo, hi;
} Range;

typedef struct Shader {
    id<MTLFunction> vertex, fragment;       /* nil if it does not compile */
} Shader;

typedef struct PipelineKey {
    const Shader *vs, *fs;
} PipelineKey;

typedef struct ViewKey {
    uint32_t off, pitch, width, height;
    uint32_t format;                        /* MTLPixelFormat */
    uint32_t usage;
    MTLTextureSwizzleChannels swizzle;
} ViewKey;

/* a texture converted or tiled for the GPU */
typedef struct CopyKey {
    uint32_t off, width, height, depth, pitch, size;
    uint8_t format, dim, levels, is_signed, gamma, yuv, pad[2];
} CopyKey;

/* a render target drawn to a copy, as its rows are not aligned for Metal */
typedef struct Staged {
    uint8_t *ptr;                           /* NULL if not staged */
    uint32_t pitch;
} Staged;

typedef struct Copy {
    id<MTLTexture> tex;
    uint64_t version;
    uint64_t size;                          /* of tex */
} Copy;

struct R300Renderer {
    id<MTLDevice> dev;
    id<MTLCommandQueue> queue;
    id<MTLBuffer> vram;
    uint8_t *vram_ptr;
    size_t vram_size;
    bool quad_ops, bc;

    GHashTable *fragment;                   /* R300FsKey -> Shader */
    GHashTable *vertex;                     /* R300VsKey -> Shader */
    GHashTable *pipelines;                  /* PipelineKey -> pipeline */
    GHashTable *samplers;                   /* key -> MTLSamplerState */
    GHashTable *views;                      /* ViewKey -> MTLTexture */
    GHashTable *copies;                     /* CopyKey -> Copy */
    uint64_t copy_bytes;

    /* memory for vertices and staged texels; reused after finish() */
    NSMutableArray<id<MTLBuffer>> *arena;
    NSUInteger arena_chunk;
    size_t arena_used;
    uint64_t arena_total;                   /* used since the last finish() */
    uint64_t arena_size;                    /* allocated */

    id<MTLCommandBuffer> cmd, last;
    id<MTLRenderCommandEncoder> enc;
    unsigned batch;

    /* the open render pass */
    R300Target target[R300_NUM_TARGETS], depth;
    unsigned num_targets, depth_bpp;
    uint32_t width, height;
    Range pass_writes[R300_NUM_TARGETS + 1];
    unsigned num_pass_writes;
    Staged staged[R300_NUM_TARGETS + 1];    /* depth comes last */
    bool any_staged;

    /* VRAM the GPU may still be writing */
    Range pending[MAX_PENDING];
    unsigned num_pending;

    id<MTLBuffer> zpass;
    id<MTLTexture> scanout;
    ViewKey scanout_key;
    bool failed;                            /* an error has been reported */
};

static guint bytes_hash(const void *p, size_t size)
{
    const uint8_t *b = p;
    uint64_t h = size, v;

    for (; size >= 8; size -= 8, b += 8) {
        memcpy(&v, b, 8);
        h = (h ^ v) * 0x9e3779b97f4a7c15ull;
        h ^= h >> 32;
    }
    for (; size; size--, b++) {
        h = (h ^ *b) * 0x100000001b3ull;
    }
    return h ^ h >> 32;
}

#define KEY_FUNCS(name, type)                                           \
static guint name##_hash(gconstpointer p)                               \
{                                                                       \
    return bytes_hash(p, sizeof(type));                                 \
}                                                                       \
static gboolean name##_equal(gconstpointer a, gconstpointer b)          \
{                                                                       \
    return !memcmp(a, b, sizeof(type));                                 \
}

KEY_FUNCS(fs_key, R300FsKey)
KEY_FUNCS(vs_key, R300VsKey)
KEY_FUNCS(pipeline_key, PipelineKey)
KEY_FUNCS(view_key, ViewKey)
KEY_FUNCS(copy_key, CopyKey)

static void release_object(gpointer p)
{
    [(id)p release];
}

static void shader_free(gpointer p)
{
    Shader *s = p;

    [s->vertex release];
    [s->fragment release];
    g_free(s);
}

static void copy_free(gpointer p)
{
    Copy *c = p;

    [c->tex release];
    g_free(c);
}

static bool overlaps(const Range *r, unsigned n, uint64_t lo, uint64_t hi)
{
    for (unsigned i = 0; i < n; i++) {
        if (lo < r[i].hi && r[i].lo < hi) {
            return true;
        }
    }
    return false;
}

static void add_pending(R300Renderer *r, Range x)
{
    for (unsigned i = 0; i < r->num_pending; i++) {
        Range *p = &r->pending[i];

        if (x.lo <= p->hi && p->lo <= x.hi) {
            p->lo = MIN(p->lo, x.lo);
            p->hi = MAX(p->hi, x.hi);
            return;
        }
    }
    if (r->num_pending == MAX_PENDING) {
        /* give up on precision */
        r->pending[0] = (Range) { 0, r->vram_size };
        r->num_pending = 1;
        return;
    }
    r->pending[r->num_pending++] = x;
}

/* ---- command buffers ---- */

static void end_pass(R300Renderer *r)
{
    if (r->enc) {
        [r->enc endEncoding];
        [r->enc release];
        r->enc = nil;
    }
}

static void submit(R300Renderer *r)
{
    end_pass(r);
    r->batch = 0;
    if (r->cmd) {
        [r->cmd commit];
        [r->last release];
        r->last = r->cmd;
        r->cmd = nil;
    }
}

/* Wait for the GPU. What is in the arena stays there. */
static void wait_gpu(R300Renderer *r)
{
    submit(r);
    if (r->last) {
        [r->last waitUntilCompleted];
        if (r->last.status == MTLCommandBufferStatusError && !r->failed) {
            r->failed = true;
            warn_report("ati-r300: the host GPU gave up on a draw: %s",
                        r->last.error.localizedDescription.UTF8String);
        }
        [r->last release];
        r->last = nil;
    }
    r->num_pending = 0;
}

static void metal_finish(R300Renderer *r)
{
    wait_gpu(r);
    /* do not hold on to the memory of an exceptional batch */
    while (r->arena_size > ARENA_KEEP && r->arena.count) {
        r->arena_size -= r->arena.lastObject.length;
        [r->arena removeLastObject];
    }
    r->arena_chunk = 0;
    r->arena_used = 0;
    r->arena_total = 0;
}

/* Memory the GPU can read, until finish(). */
static id<MTLBuffer> arena_alloc(R300Renderer *r, size_t size, size_t align,
                                 NSUInteger *offset)
{
    id<MTLBuffer> buf;

    r->arena_used = ROUND_UP(r->arena_used, align);
    while (r->arena_chunk < r->arena.count &&
           r->arena_used + size > r->arena[r->arena_chunk].length) {
        r->arena_chunk++;
        r->arena_used = 0;
    }
    if (r->arena_chunk == r->arena.count) {
        buf = [r->dev newBufferWithLength:MAX(size, ARENA_CHUNK)
                                  options:MTLResourceStorageModeShared];
        if (!buf) {
            return nil;
        }
        r->arena_size += buf.length;
        [r->arena addObject:buf];
        [buf release];
        r->arena_used = 0;
    }
    buf = r->arena[r->arena_chunk];
    *offset = r->arena_used;
    r->arena_used += size;
    r->arena_total += size;
    return buf;
}

/* ---- shaders and pipelines ---- */

static id<MTLLibrary> compile(R300Renderer *r, char *source)
{
    MTLCompileOptions *opts = [[[MTLCompileOptions alloc] init] autorelease];
    NSError *err = nil;
    id<MTLLibrary> lib;

    /* 0 * infinity has to be what the program says */
    opts.fastMathEnabled = NO;
    opts.preserveInvariance = YES;
    opts.languageVersion = MTLLanguageVersion2_3;
    lib = [r->dev newLibraryWithSource:@(source) options:opts error:&err];
    if (!lib) {
        error_report("ati-r300: shader does not compile: %s",
                     err.localizedDescription.UTF8String);
        qemu_log_mask(LOG_UNIMP, "%s\n", source);
    }
    g_free(source);
    return [lib autorelease];
}

static const Shader *fragment_shader(R300Renderer *r, const R300FsKey *key)
{
    Shader *s = g_hash_table_lookup(r->fragment, key);
    id<MTLLibrary> lib;

    if (s) {
        return s;
    }
    s = g_new0(Shader, 1);
    lib = compile(r, r300_msl_fragment(key, r->quad_ops));
    s->vertex = [lib newFunctionWithName:@"v"];
    s->fragment = [lib newFunctionWithName:@"f"];
    g_hash_table_insert(r->fragment, g_memdup2(key, sizeof(*key)), s);
    return s;
}

static const Shader *vertex_shader(R300Renderer *r, const R300VsKey *key)
{
    Shader *s = g_hash_table_lookup(r->vertex, key);

    if (!s) {
        s = g_new0(Shader, 1);
        s->vertex = [compile(r, r300_msl_vertex(key)) newFunctionWithName:@"v"];
        g_hash_table_insert(r->vertex, g_memdup2(key, sizeof(*key)), s);
    }
    return s;
}

static MTLPixelFormat target_format(R300CbView view)
{
    static const MTLPixelFormat f[CBV__MAX] = {
        [CBV_8888] = MTLPixelFormatRGBA8Unorm,
        [CBV_565] = MTLPixelFormatB5G6R5Unorm,
        [CBV_1555] = MTLPixelFormatBGR5A1Unorm,
        [CBV_4444] = MTLPixelFormatABGR4Unorm,
        [CBV_I8] = MTLPixelFormatR8Unorm,
        [CBV_UV88] = MTLPixelFormatRG8Unorm,
        [CBV_16] = MTLPixelFormatR16Unorm,
        [CBV_16_16] = MTLPixelFormatRG16Unorm,
        [CBV_16_16_16_16] = MTLPixelFormatRGBA16Unorm,
        [CBV_16F] = MTLPixelFormatR16Float,
        [CBV_16F_16F] = MTLPixelFormatRG16Float,
        [CBV_16F_16F_16F_16F] = MTLPixelFormatRGBA16Float,
        [CBV_32F] = MTLPixelFormatR32Float,
        [CBV_32F_32F] = MTLPixelFormatRG32Float,
        [CBV_32F_32F_32F_32F] = MTLPixelFormatRGBA32Float,
    };

    return f[view];
}

static MTLPixelFormat depth_format(unsigned bpp)
{
    return bpp == 2 ? MTLPixelFormatR16Uint : MTLPixelFormatR32Uint;
}

static id<MTLRenderPipelineState> pipeline(R300Renderer *r, const R300Draw *d)
{
    PipelineKey key;
    MTLRenderPipelineDescriptor *desc;
    id<MTLRenderPipelineState> state;
    NSError *err = nil;

    if (g_hash_table_size(r->fragment) >= MAX_LIBRARIES ||
        g_hash_table_size(r->vertex) >= MAX_LIBRARIES ||
        g_hash_table_size(r->pipelines) >= MAX_PIPELINES) {
        /* the pipeline keys point at the shaders */
        g_hash_table_remove_all(r->pipelines);
        g_hash_table_remove_all(r->fragment);
        g_hash_table_remove_all(r->vertex);
    }
    key.fs = fragment_shader(r, &d->fs);
    key.vs = d->vs ? vertex_shader(r, d->vs) : key.fs;
    if (!key.fs->fragment || !key.vs->vertex) {
        return nil;
    }
    if (g_hash_table_lookup_extended(r->pipelines, &key, NULL,
                                     (gpointer *)&state)) {
        return state;
    }
    desc = [[[MTLRenderPipelineDescriptor alloc] init] autorelease];
    desc.vertexFunction = key.vs->vertex;
    desc.fragmentFunction = key.fs->fragment;
    for (unsigned i = 0; i < d->fs.num_targets; i++) {
        desc.colorAttachments[i].pixelFormat = target_format(d->target[i].view);
    }
    if (d->fs.depth_bpp) {
        desc.colorAttachments[d->fs.num_targets].pixelFormat =
            depth_format(d->fs.depth_bpp);
    }
    state = [r->dev newRenderPipelineStateWithDescriptor:desc error:&err];
    if (!state) {
        error_report("ati-r300: no pipeline: %s",
                     err.localizedDescription.UTF8String);
    }
    g_hash_table_insert(r->pipelines, g_memdup2(&key, sizeof(key)), state);
    return state;
}

/* ---- textures ---- */

/* A linear texture that looks at buf, or nil if the GPU cannot do that. */
static id<MTLTexture> linear_texture(R300Renderer *r, id<MTLBuffer> buf,
                                     const ViewKey *key)
{
    MTLTextureDescriptor *desc;
    NSUInteger align =
        [r->dev minimumLinearTextureAlignmentForPixelFormat:key->format];

    if (key->off % align || key->pitch % align) {
        return nil;
    }
    desc = [MTLTextureDescriptor
        texture2DDescriptorWithPixelFormat:key->format
                                     width:key->width
                                    height:key->height
                                 mipmapped:NO];
    desc.storageMode = MTLStorageModeShared;
    desc.usage = key->usage;
    desc.swizzle = key->swizzle;
    return [buf newTextureWithDescriptor:desc offset:key->off
                             bytesPerRow:key->pitch];
}

/*
 * The same for video memory, remembered. Making room for another texture may
 * throw this one out, so it is kept alive until the end of the draw.
 */
static id<MTLTexture> vram_view(R300Renderer *r, const ViewKey *key)
{
    id<MTLTexture> tex = (id)g_hash_table_lookup(r->views, key);

    if (!tex) {
        tex = linear_texture(r, r->vram, key);
        if (!tex) {
            return nil;
        }
        if (g_hash_table_size(r->views) >= MAX_VIEWS) {
            g_hash_table_remove_all(r->views);
        }
        g_hash_table_insert(r->views, g_memdup2(key, sizeof(*key)), tex);
    }
    return [[tex retain] autorelease];
}

/*
 * The Metal format whose memory layout is that of the texture, with the
 * swizzle that returns X, Y, Z, W, or MTLPixelFormatInvalid.
 */
static MTLPixelFormat native_format(const R300Texture *t,
                                    MTLTextureSwizzleChannels *swz)
{
    const MTLTextureSwizzle R = MTLTextureSwizzleRed, G = MTLTextureSwizzleGreen,
                            B = MTLTextureSwizzleBlue, One = MTLTextureSwizzleOne,
                            Alpha = MTLTextureSwizzleAlpha;
    bool sgn = t->is_signed == 0xf, plain = !t->is_signed && !t->gamma;

    *swz = MTLTextureSwizzleChannelsDefault;
    if (t->yuv) {
        return MTLPixelFormatInvalid;
    }
    switch (t->format) {
    case TXF_W8Z8Y8X8:
        return plain ? MTLPixelFormatRGBA8Unorm :
               !t->is_signed ? MTLPixelFormatRGBA8Unorm_sRGB :
               sgn && !t->gamma ? MTLPixelFormatRGBA8Snorm
                                : MTLPixelFormatInvalid;
    case TXF_16F:
        return MTLPixelFormatR16Float;
    case TXF_16F_16F:
        return MTLPixelFormatRG16Float;
    case TXF_16F_16F_16F_16F:
        return MTLPixelFormatRGBA16Float;
    case TXF_32F:
        return MTLPixelFormatR32Float;
    case TXF_32F_32F:
        return MTLPixelFormatRG32Float;
    case TXF_32F_32F_32F_32F:
        return MTLPixelFormatRGBA32Float;
    }
    if (!plain) {
        return MTLPixelFormatInvalid;
    }
    switch (t->format) {
    case TXF_X8:
        return MTLPixelFormatR8Unorm;
    case TXF_X16:
        return MTLPixelFormatR16Unorm;
    case TXF_Y8X8:
        return MTLPixelFormatRG8Unorm;
    case TXF_Y16X16:
        return MTLPixelFormatRG16Unorm;
    case TXF_W16Z16Y16X16:
        return MTLPixelFormatRGBA16Unorm;
    case TXF_W2Z10Y10X10:
        return MTLPixelFormatRGB10A2Unorm;
    case TXF_Z5Y6X5:
        *swz = MTLTextureSwizzleChannelsMake(B, G, R, One);
        return MTLPixelFormatB5G6R5Unorm;
    case TXF_W1Z5Y5X5:
        *swz = MTLTextureSwizzleChannelsMake(B, G, R, Alpha);
        return MTLPixelFormatBGR5A1Unorm;
    case TXF_W4Z4Y4X4:
        *swz = MTLTextureSwizzleChannelsMake(Alpha, B, G, R);
        return MTLPixelFormatABGR4Unorm;
    default:
        return MTLPixelFormatInvalid;
    }
}

static MTLPixelFormat block_format(R300Renderer *r, const R300Texture *t)
{
    if (!r->bc || t->gamma || t->width % 4 || t->height % 4) {
        return MTLPixelFormatInvalid;
    }
    if (@available(macOS 10.11, iOS 16.4, *)) {
        switch (t->format) {
        case TXF_DXT1:
            return MTLPixelFormatBC1_RGBA;
        case TXF_DXT3:
            return MTLPixelFormatBC2_RGBA;
        case TXF_DXT5:
            return MTLPixelFormatBC3_RGBA;
        }
    }
    return MTLPixelFormatInvalid;
}

/* A texture with a copy of the texels at base. */
static id<MTLTexture> copy_texture(R300Renderer *r, const R300Texture *t,
                                   const uint8_t *base)
{
    MTLTextureDescriptor *desc = [[[MTLTextureDescriptor alloc] init] autorelease];
    MTLTextureSwizzleChannels swz;
    MTLPixelFormat fmt = native_format(t, &swz);
    bool block = false, convert = false;
    g_autofree float (*row)[4] = NULL;
    g_autofree __fp16 *half = NULL;
    id<MTLTexture> tex;

    if (fmt == MTLPixelFormatInvalid) {
        fmt = block_format(r, t);
        block = fmt != MTLPixelFormatInvalid;
        if (!block) {
            fmt = MTLPixelFormatRGBA16Float;
            convert = true;
            row = g_malloc_n(t->width, sizeof(*row));
            half = g_malloc_n(t->width * t->height, 4 * sizeof(*half));
        }
    }
    desc.textureType = t->dim == 1 ? MTLTextureType3D :
                       t->dim == 2 ? MTLTextureTypeCube : MTLTextureType2D;
    if (t->dim == 2 && t->width != t->height) {
        return nil;
    }
    desc.pixelFormat = fmt;
    desc.width = t->width;
    desc.height = t->height;
    desc.depth = t->dim == 1 ? t->depth : 1;
    desc.mipmapLevelCount = t->levels;
    desc.storageMode = MTLStorageModeShared;
    desc.usage = MTLTextureUsageShaderRead;
    desc.swizzle = swz;
    tex = [r->dev newTextureWithDescriptor:desc];
    if (!tex) {
        return nil;
    }
    for (unsigned l = 0; l < t->levels; l++) {
        uint32_t w = r300_minify(t->width, l), h = r300_minify(t->height, l);

        for (unsigned z = 0; z < r300_tex_slices(t, l); z++) {
            const uint8_t *src = base + t->level_off[l] +
                                 (uint64_t)z * t->level_slice[l];
            size_t pitch = t->level_pitch[l];

            if (convert) {
                for (uint32_t y = 0; y < h; y++) {
                    r300_tex_decode_row(t, src, l, y, w, row);
                    for (uint32_t x = 0; x < w * 4; x++) {
                        half[(size_t)y * w * 4 + x] = row[x / 4][x % 4];
                    }
                }
                src = (const uint8_t *)half;
                pitch = w * 8;
            }
            [tex replaceRegion:MTLRegionMake3D(0, 0, t->dim == 1 ? z : 0, w, h, 1)
                   mipmapLevel:l
                         slice:t->dim == 2 ? z : 0
                     withBytes:src
                   bytesPerRow:pitch
                 bytesPerImage:t->dim == 1 ? pitch * (block ? (h + 3) / 4 : h) : 0];
        }
    }
    return tex;
}

static id<MTLTexture> copied_texture(R300Renderer *r, const R300Texture *t)
{
    CopyKey key = {
        .off = t->vram_off, .width = t->width, .height = t->height,
        .depth = t->depth, .pitch = t->level_pitch[0], .size = t->size,
        .format = t->format, .dim = t->dim, .levels = t->levels,
        .is_signed = t->is_signed, .gamma = t->gamma, .yuv = t->yuv,
    };
    Copy *c = g_hash_table_lookup(r->copies, &key);

    if (c && c->version == t->version) {
        return [[c->tex retain] autorelease];
    }
    if (overlaps(r->pending, r->num_pending, t->vram_off,
                 (uint64_t)t->vram_off + t->size)) {
        wait_gpu(r);
    }
    if (!c) {
        if (g_hash_table_size(r->copies) >= MAX_COPIES ||
            r->copy_bytes > MAX_COPY_BYTES) {
            g_hash_table_remove_all(r->copies);
            r->copy_bytes = 0;
        }
        c = g_new0(Copy, 1);
        g_hash_table_insert(r->copies, g_memdup2(&key, sizeof(key)), c);
    }
    /* earlier draws keep the texture they were encoded with */
    [c->tex release];
    c->tex = copy_texture(r, t, r->vram_ptr + t->vram_off);
    r->copy_bytes -= c->size;
    c->size = c->tex.allocatedSize;
    r->copy_bytes += c->size;
    c->version = t->version;
    return [[c->tex retain] autorelease];
}

/* An owned or remembered texture; *direct if it looks at video memory. */
static id<MTLTexture> get_texture(R300Renderer *r, const R300Texture *t,
                                  bool *direct)
{
    ViewKey key = {
        .off = t->vram_off, .pitch = t->level_pitch[0], .width = t->width,
        .height = t->height, .usage = MTLTextureUsageShaderRead,
    };
    id<MTLTexture> tex = nil;

    *direct = false;
    if (!t->dim && t->levels == 1) {
        key.format = native_format(t, &key.swizzle);
    }
    if (t->data) {
        if (key.format) {
            id<MTLBuffer> buf = t->stage;

            key.off = t->data - (const uint8_t *)buf.contents;
            tex = [linear_texture(r, buf, &key) autorelease];
        }
        return tex ?: [copy_texture(r, t, t->data) autorelease];
    }
    if (key.format) {
        tex = vram_view(r, &key);
        *direct = tex != nil;
    }
    return tex ?: copied_texture(r, t);
}

static id<MTLSamplerState> get_sampler(R300Renderer *r, const R300Texture *t,
                                       const R300FsUnit *unit)
{
    static const MTLSamplerAddressMode wrap[8] = {
        MTLSamplerAddressModeRepeat, MTLSamplerAddressModeMirrorRepeat,
        /* the shader mirrors, as not all GPUs can */
        MTLSamplerAddressModeClampToEdge, MTLSamplerAddressModeClampToEdge,
        MTLSamplerAddressModeClampToEdge, MTLSamplerAddressModeClampToEdge,
        MTLSamplerAddressModeClampToZero, MTLSamplerAddressModeClampToZero,
    };
    /* where the border counts, sample 0; the shader adds the colour */
    unsigned border = t->dim == 2 ? 0 : unit->border & 7;
    unsigned mag = t->mag >= 2, min = t->min >= 2;
    unsigned mip = t->levels > 1 ? t->mip : 0;
    unsigned aniso = min && t->min == 3 ? t->aniso : 0;
    uint32_t key = t->wrap[0] | t->wrap[1] << 3 | t->wrap[2] << 6 | mag << 9 |
                   min << 10 | mip << 11 | t->max_level << 13 | aniso << 17 |
                   (uint32_t)t->levels << 20 | border << 24;
    id<MTLSamplerState> s =
        (id)g_hash_table_lookup(r->samplers, GUINT_TO_POINTER(key));
    MTLSamplerDescriptor *desc;

    if (s) {
        return s;
    }
    desc = [[[MTLSamplerDescriptor alloc] init] autorelease];
    desc.sAddressMode = wrap[border & 1 ? 6 : t->wrap[0]];
    desc.tAddressMode = wrap[border & 2 ? 6 : t->wrap[1]];
    desc.rAddressMode = wrap[border & 4 ? 6 : t->wrap[2]];
    desc.magFilter = mag ? MTLSamplerMinMagFilterLinear
                         : MTLSamplerMinMagFilterNearest;
    desc.minFilter = min ? MTLSamplerMinMagFilterLinear
                         : MTLSamplerMinMagFilterNearest;
    desc.mipFilter = mip >= 2 ? MTLSamplerMipFilterLinear
                              : MTLSamplerMipFilterNearest;
    desc.lodMinClamp = t->max_level;
    /* a little above, or Metal would take the filter for magnification */
    desc.lodMaxClamp = mip ? t->levels - 1 : t->max_level + 0.25f;
    desc.maxAnisotropy = 1u << aniso;
    s = [r->dev newSamplerStateWithDescriptor:desc];
    if (g_hash_table_size(r->samplers) >= MAX_SAMPLERS) {
        g_hash_table_remove_all(r->samplers);
    }
    g_hash_table_insert(r->samplers, GUINT_TO_POINTER(key), s);
    return s;
}

/* Metal reads 1 outside of a texture whose format has no fourth channel. */
static bool has_w(const R300Texture *t, id<MTLTexture> tex)
{
    switch (tex.pixelFormat) {
    case MTLPixelFormatR8Unorm:
    case MTLPixelFormatRG8Unorm:
    case MTLPixelFormatR16Unorm:
    case MTLPixelFormatRG16Unorm:
    case MTLPixelFormatB5G6R5Unorm:
    case MTLPixelFormatR16Float:
    case MTLPixelFormatRG16Float:
    case MTLPixelFormatR32Float:
    case MTLPixelFormatRG32Float:
        return false;
    default:
        return true;
    }
}

/* ---- draws ---- */

static Range target_range(const R300Target *t, uint32_t height)
{
    return (Range) { t->vram_off, t->vram_off + (uint64_t)t->pitch * height };
}

static id<MTLTexture> target_view(R300Renderer *r, const R300Target *t,
                                  MTLPixelFormat format, unsigned bpp,
                                  uint32_t height, Staged *st)
{
    ViewKey key = {
        .off = t->vram_off, .pitch = t->pitch, .width = t->pitch / bpp,
        .height = height, .format = format,
        .usage = MTLTextureUsageRenderTarget,
        .swizzle = MTLTextureSwizzleChannelsDefault,
    };
    id<MTLTexture> tex = vram_view(r, &key);
    id<MTLBuffer> buf;
    NSUInteger off;

    if (tex) {
        return tex;
    }
    /* small levels of a mipmap: use a copy, and wait for the result */
    wait_gpu(r);
    key.pitch = ROUND_UP(t->pitch, 256);
    buf = arena_alloc(r, (size_t)key.pitch * height, 256, &off);
    if (!buf) {
        return nil;
    }
    key.off = off;
    tex = [linear_texture(r, buf, &key) autorelease];
    if (!tex) {
        return nil;
    }
    r->any_staged = true;
    st->ptr = (uint8_t *)buf.contents + off;
    st->pitch = key.pitch;
    for (uint32_t y = 0; y < height; y++) {
        memcpy(st->ptr + (size_t)y * key.pitch,
               r->vram_ptr + t->vram_off + (size_t)y * t->pitch, t->pitch);
    }
    return tex;
}

/* Finish a draw to staged targets. */
static void unstage(R300Renderer *r)
{
    wait_gpu(r);
    for (unsigned i = 0; i < r->num_targets + !!r->depth_bpp; i++) {
        const R300Target *t = i < r->num_targets ? &r->target[i] : &r->depth;
        const Staged *st = &r->staged[i];

        for (uint32_t y = 0; st->ptr && y < r->height; y++) {
            memcpy(r->vram_ptr + t->vram_off + (size_t)y * t->pitch,
                   st->ptr + (size_t)y * st->pitch, t->pitch);
        }
    }
    r->any_staged = false;
}

static bool same_target(const R300Target *a, const R300Target *b)
{
    return a->vram_off == b->vram_off && a->pitch == b->pitch &&
           a->view == b->view;
}

/* Open a render pass for d, unless the open one will do. */
static bool begin_pass(R300Renderer *r, const R300Draw *d)
{
    unsigned nt = d->fs.num_targets, bpp = 0;
    bool same = r->enc && r->num_targets == nt &&
                r->depth_bpp == d->fs.depth_bpp && d->scissor[3] <= r->height;
    MTLRenderPassDescriptor *desc;

    for (unsigned i = 0; i < nt; i++) {
        same = same && same_target(&r->target[i], &d->target[i]);
        bpp += r300_cb_bpp(d->target[i].view);
    }
    if (d->fs.depth_bpp) {
        same = same && same_target(&r->depth, &d->depth);
    }
    if (same) {
        return true;
    }
    if (bpp + d->fs.depth_bpp > 64) {
        return false;                   /* more than tiles can hold */
    }
    end_pass(r);

    desc = [MTLRenderPassDescriptor renderPassDescriptor];
    r->num_pass_writes = 0;
    memset(r->staged, 0, sizeof(r->staged));
    r->any_staged = false;
    r->width = R300_MAX_DIM;
    /*
     * No taller than what is drawn: the GPU may write back whole tiles, and
     * other surfaces follow right after this one.
     */
    r->height = d->scissor[3];
    for (unsigned i = 0; i < nt + !!d->fs.depth_bpp; i++) {
        const R300Target *t = i < nt ? &d->target[i] : &d->depth;
        unsigned tbpp = i < nt ? r300_cb_bpp(t->view) : d->fs.depth_bpp;
        id<MTLTexture> tex = target_view(r, t, i < nt ? target_format(t->view)
                                                      : depth_format(tbpp),
                                         tbpp, r->height, &r->staged[i]);

        if (!tex) {
            return false;
        }
        desc.colorAttachments[i].texture = tex;
        desc.colorAttachments[i].loadAction = MTLLoadActionLoad;
        desc.colorAttachments[i].storeAction = MTLStoreActionStore;
        r->width = MIN(r->width, tex.width);
        r->pass_writes[r->num_pass_writes++] = target_range(t, r->height);
    }
    if (!r->cmd) {
        r->cmd = [[r->queue commandBuffer] retain];
    }
    r->enc = [[r->cmd renderCommandEncoderWithDescriptor:desc] retain];
    if (!r->enc) {
        return false;
    }
    memcpy(r->target, d->target, sizeof(r->target));
    r->depth = d->depth;
    r->num_targets = nt;
    r->depth_bpp = d->fs.depth_bpp;
    /* all targets share R300_MAX_DIM as the range of clip space */
    [r->enc setViewport:(MTLViewport) { 0, 0, R300_MAX_DIM, R300_MAX_DIM, 0, 1 }];
    [r->enc setFragmentBuffer:r->zpass offset:0 atIndex:1];
    for (unsigned i = 0; i < r->num_pass_writes; i++) {
        add_pending(r, r->pass_writes[i]);
    }
    return true;
}

static void draw_locked(R300Renderer *r, const R300Draw *d)
{
    size_t vsize = (size_t)d->num_verts * d->stride * 16;
    size_t isize = (d->num_tri_indices + d->num_line_indices) * sizeof(uint32_t);
    id<MTLTexture> tex[R300_NUM_TEX] = { nil };
    id<MTLRenderPipelineState> pipe;
    id<MTLBuffer> vbuf, ibuf, ubuf = nil;
    NSUInteger voff, ioff, uoff = 0;
    R300FsUniforms u = d->u;
    bool feedback = false;

    pipe = pipeline(r, d);
    if (!pipe || ((d->cull & 3) == 3 && !d->num_line_indices)) {
        return;
    }
    /* textures first: copying one may have to wait for the GPU */
    for (unsigned i = 0; i < R300_NUM_TEX; i++) {
        const R300Texture *t = &d->tex[i];
        bool direct;

        if (!((d->fs.units >> i) & 1) || d->fs.unit[i].dim == R300_DIM_NONE) {
            continue;
        }
        tex[i] = get_texture(r, t, &direct);
        if (!tex[i]) {
            return;
        }
        if (direct && r->enc) {
            feedback |= overlaps(r->pass_writes, r->num_pass_writes,
                                 t->vram_off, (uint64_t)t->vram_off + t->size);
        }
        if (d->fs.unit[i].border && !has_w(t, tex[i])) {
            u.border[i][3] = 0.0f;
        }
    }
    vbuf = arena_alloc(r, vsize, 16, &voff);
    if (!vbuf) {
        return;
    }
    memcpy((uint8_t *)vbuf.contents + voff, d->verts, vsize);
    ibuf = arena_alloc(r, isize, 16, &ioff);
    if (!ibuf) {
        return;
    }
    memcpy((uint8_t *)ibuf.contents + ioff, d->indices, isize);
    if (d->vs) {
        ubuf = arena_alloc(r, sizeof(*d->vsu), 256, &uoff);
        if (!ubuf) {
            return;
        }
        memcpy((uint8_t *)ubuf.contents + uoff, d->vsu, sizeof(*d->vsu));
    }

    if (feedback) {
        /* what this pass has drawn becomes readable when it ends */
        end_pass(r);
    }
    if (!begin_pass(r, d) || d->scissor[0] >= r->width) {
        return;
    }
    [r->enc setRenderPipelineState:pipe];
    [r->enc setScissorRect:(MTLScissorRect) {
        d->scissor[0], d->scissor[1],
        MIN(d->scissor[2], r->width) - d->scissor[0],
        d->scissor[3] - d->scissor[1],
    }];
    [r->enc setFrontFacingWinding:d->cull & 4 ? MTLWindingClockwise
                                              : MTLWindingCounterClockwise];
    [r->enc setCullMode:d->cull & 1 ? MTLCullModeFront :
                        d->cull & 2 ? MTLCullModeBack : MTLCullModeNone];
    [r->enc setVertexBuffer:vbuf offset:voff atIndex:0];
    if (ubuf) {
        [r->enc setVertexBuffer:ubuf offset:uoff atIndex:1];
    }
    [r->enc setFragmentBytes:&u length:sizeof(u) atIndex:0];
    for (unsigned i = 0; i < R300_NUM_TEX; i++) {
        if (tex[i]) {
            [r->enc setFragmentTexture:tex[i] atIndex:i];
            [r->enc setFragmentSamplerState:get_sampler(r, &d->tex[i], &d->fs.unit[i])
                                     atIndex:i];
        }
    }
    if (d->num_tri_indices && (d->cull & 3) != 3) {
        [r->enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle
                           indexCount:d->num_tri_indices
                            indexType:MTLIndexTypeUInt32
                          indexBuffer:ibuf
                    indexBufferOffset:ioff];
    }
    if (d->num_line_indices) {
        [r->enc drawIndexedPrimitives:MTLPrimitiveTypeLine
                           indexCount:d->num_line_indices
                            indexType:MTLIndexTypeUInt32
                          indexBuffer:ibuf
                    indexBufferOffset:ioff + d->num_tri_indices * 4];
    }
    if (r->any_staged) {
        unstage(r);
    }
    if (++r->batch >= BATCH_DRAWS) {
        submit(r);
    }
}

static void metal_draw(R300Renderer *r, const R300Draw *d)
{
    @autoreleasepool {
        draw_locked(r, d);
        if (r->arena_total > ARENA_MAX) {
            metal_finish(r);
        }
    }
}

static void metal_finish_pool(R300Renderer *r)
{
    @autoreleasepool {
        metal_finish(r);
    }
}

static uint8_t *metal_stage(R300Renderer *r, size_t len, void **handle)
{
    @autoreleasepool {
        NSUInteger off;
        /* any linear texture may start here */
        id<MTLBuffer> buf = arena_alloc(r, len, 256, &off);

        *handle = buf;
        return buf ? (uint8_t *)buf.contents + off : NULL;
    }
}

static uint32_t metal_zpass(R300Renderer *r, uint32_t reset_to)
{
    uint32_t *p = r->zpass.contents, v = *p;

    *p = reset_to;
    return v;
}

static void *metal_scanout_texture(R300Renderer *r, void *device, uint32_t off,
                                   uint32_t pitch, uint32_t width,
                                   uint32_t height)
{
    ViewKey key = {
        .off = off, .pitch = pitch, .width = width, .height = height,
        .format = MTLPixelFormatBGRA8Unorm, .usage = MTLTextureUsageShaderRead,
        .swizzle = MTLTextureSwizzleChannelsDefault,
    };

    if (device != r->dev) {
        return NULL;
    }
    if (r->scanout && view_key_equal(&key, &r->scanout_key)) {
        return r->scanout;
    }
    @autoreleasepool {
        [r->scanout release];
        r->scanout = linear_texture(r, r->vram, &key);
        r->scanout_key = key;
    }
    return r->scanout;
}

static void metal_destroy(R300Renderer *r)
{
    @autoreleasepool {
        metal_finish(r);
        g_hash_table_destroy(r->pipelines);
        g_hash_table_destroy(r->fragment);
        g_hash_table_destroy(r->vertex);
        g_hash_table_destroy(r->samplers);
        g_hash_table_destroy(r->views);
        g_hash_table_destroy(r->copies);
        [r->scanout release];
        [r->arena release];
        [r->zpass release];
        [r->vram release];
        [r->queue release];
        [r->dev release];
        g_free(r);
    }
}

static R300Renderer *metal_create(uint8_t *vram, size_t size, Error **errp)
{
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        R300Renderer *r;

        if (!dev || ![dev supportsFamily:MTLGPUFamilyApple2]) {
            error_setg(errp, "no Apple GPU");
            [dev release];
            return NULL;
        }
        r = g_new0(R300Renderer, 1);
        r->dev = dev;
        r->queue = [dev newCommandQueue];
        r->vram_ptr = vram;
        r->vram_size = size;
        r->vram = [dev newBufferWithBytesNoCopy:vram
                                         length:size
                                        options:MTLResourceStorageModeShared
                                    deallocator:nil];
        r->zpass = [dev newBufferWithLength:16
                                    options:MTLResourceStorageModeShared];
        r->arena = [[NSMutableArray alloc] init];
        r->quad_ops = [dev supportsFamily:MTLGPUFamilyApple4];
        if (@available(macOS 11.0, iOS 16.4, *)) {
            r->bc = dev.supportsBCTextureCompression;
        }
        r->fragment = g_hash_table_new_full(fs_key_hash, fs_key_equal, g_free,
                                            shader_free);
        r->vertex = g_hash_table_new_full(vs_key_hash, vs_key_equal, g_free,
                                          shader_free);
        r->pipelines = g_hash_table_new_full(pipeline_key_hash,
                                             pipeline_key_equal, g_free,
                                             release_object);
        r->samplers = g_hash_table_new_full(NULL, NULL, NULL, release_object);
        r->views = g_hash_table_new_full(view_key_hash, view_key_equal, g_free,
                                         release_object);
        r->copies = g_hash_table_new_full(copy_key_hash, copy_key_equal, g_free,
                                          copy_free);
        if (!r->queue || !r->vram || !r->zpass) {
            error_setg(errp, "video memory cannot be shared with the GPU");
            metal_destroy(r);
            return NULL;
        }
        return r;
    }
}

const R300RendererOps r300_metal_ops = {
    .name = "metal",
    .gpu_vertex_shading = true,
    .create = metal_create,
    .destroy = metal_destroy,
    .stage = metal_stage,
    .draw = metal_draw,
    .finish = metal_finish_pool,
    .zpass = metal_zpass,
    .scanout_texture = metal_scanout_texture,
};
