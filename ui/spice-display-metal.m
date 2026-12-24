/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "ui/egl-helpers.h"
#include "ui/spice-display.h"
#include <CoreGraphics/CoreGraphics.h>
#include <IOSurface/IOSurfaceRef.h>
#include <Metal/Metal.h>

@interface SpiceDisplayMetal : NSObject

@property (nonatomic, readonly) id<MTLTexture> renderTarget;
@property (nonatomic, readonly) id<MTLCommandQueue> commandQueue;
@property (nonatomic, nullable, retain) id<MTLTexture> scanoutTexture;
/* draws a scanout whose texel layout differs from the surface's (a 10-bit or
 * float fullscreen primary into the 8-bit surface): a blit copies raw bits */
@property (nonatomic, nullable, retain) id<MTLRenderPipelineState> convertPipeline;
@property (nonatomic, assign) BOOL convertPipelineFailed;
/* the frames whose completion has not run yet */
@property (nonatomic, readonly) dispatch_group_t frames;

- (instancetype)initWithDevice:(id<MTLDevice>)device
                       surface:(IOSurfaceRef)surface
                         width:(NSInteger)width
                        height:(NSInteger)height;
- (void)drawFrameAtRect:(CGRect)rect completion:(void (^)(void))completion;

@end

@implementation SpiceDisplayMetal

- (instancetype)initWithDevice:(id<MTLDevice>)device
                       surface:(IOSurfaceRef)surface
                         width:(NSInteger)width
                        height:(NSInteger)height
{
    if (self = [super init]) {
        MTLTextureDescriptor *textureDescriptor = [[MTLTextureDescriptor alloc] init];
        /* must match the surface, which follows the guest scanout's order */
        textureDescriptor.pixelFormat =
            IOSurfaceGetPixelFormat(surface) == 'RGBA' ? MTLPixelFormatRGBA8Unorm
                                                       : MTLPixelFormatBGRA8Unorm;
        textureDescriptor.width = width;
        textureDescriptor.height = height;
        textureDescriptor.usage = MTLTextureUsageRenderTarget;
        _renderTarget = [device newTextureWithDescriptor:textureDescriptor iosurface:surface plane:0];
        [textureDescriptor release];
        if (!_renderTarget) {
            return nil;
        }
        _commandQueue = [device newCommandQueue];
        if (!_commandQueue) {
            [_renderTarget release];
            return nil;
        }
        _frames = dispatch_group_create();
    }
    return self;
}

- (void)dealloc
{
    if (_frames) {
        dispatch_release(_frames);
    }
    [_scanoutTexture release];
    [_convertPipeline release];
    [_commandQueue release];
    [_renderTarget release];
    [super dealloc];
}

/* The surface format whose texels are the same bits, 0 if there is none */
static uint32_t raw_copy_fourcc(MTLPixelFormat f)
{
    switch (f) {
    case MTLPixelFormatBGRA8Unorm:
    case MTLPixelFormatBGRA8Unorm_sRGB:
        return 'BGRA';
    case MTLPixelFormatRGBA8Unorm:
    case MTLPixelFormatRGBA8Unorm_sRGB:
        return 'RGBA';
    default:
        return 0;
    }
}

/* A full-screen triangle whose fragments read the source texel at the same
 * position, as the blit copies it.  Scanout alpha carries nothing (DXGI
 * ignores it), so the output is opaque.
 *
 * A UNORM scanout carries the same (sRGB-encoded) values whatever its depth and
 * is written as read.  A float one is scRGB (linear, can exceed 1.0): clamp it
 * to the surface's range and encode it. */
static NSString *const convert_shader_source =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct V { float4 pos [[position]]; };\n"
     "vertex V convert_vs(uint vid [[vertex_id]]) {\n"
     "    float2 p = float2((vid << 1) & 2, vid & 2);\n"
     "    return { float4(p * 2.0 - 1.0, 0.0, 1.0) };\n"
     "}\n"
     "fragment float4 convert_fs(V in [[stage_in]],\n"
     "                           texture2d<float> src [[texture(0)]],\n"
     "                           constant uint &is_linear [[buffer(0)]]) {\n"
     "    float3 c = src.read(uint2(in.pos.xy)).rgb;\n"
     "    if (is_linear) {\n"
     "        c = saturate(c);\n"
     "        c = select(1.055 * pow(c, float3(1.0 / 2.4)) - 0.055,\n"
     "                   c * 12.92, c <= 0.0031308);\n"
     "    }\n"
     "    return float4(c, 1.0);\n"
     "}\n";

/* Whether the shader can read the format, and whether it is linear */
static bool convertible(MTLPixelFormat f, bool *linear)
{
    switch (f) {
    case MTLPixelFormatRGB10A2Unorm:
    case MTLPixelFormatBGR10A2Unorm:
    case MTLPixelFormatRGBA16Unorm:
    case MTLPixelFormatB5G6R5Unorm:
    case MTLPixelFormatA1BGR5Unorm:
    case MTLPixelFormatBGR5A1Unorm:
    case MTLPixelFormatABGR4Unorm:
        *linear = false;
        return true;
    case MTLPixelFormatRGBA16Float:
    case MTLPixelFormatRG11B10Float:
        *linear = true;
        return true;
    default:
        return false;
    }
}

- (id<MTLRenderPipelineState>)pipeline
{
    if (!self.convertPipeline && !self.convertPipelineFailed) {
        id<MTLDevice> device = self.commandQueue.device;
        NSError *err = nil;
        id<MTLLibrary> lib = [device newLibraryWithSource:convert_shader_source
                                                  options:nil
                                                    error:&err];
        if (!lib) {
            error_report("spice-display-metal: conversion shader: %s",
                         err.localizedDescription.UTF8String);
            self.convertPipelineFailed = YES;
            return nil;
        }
        MTLRenderPipelineDescriptor *desc = [[MTLRenderPipelineDescriptor alloc] init];
        desc.vertexFunction = [[lib newFunctionWithName:@"convert_vs"] autorelease];
        desc.fragmentFunction = [[lib newFunctionWithName:@"convert_fs"] autorelease];
        desc.colorAttachments[0].pixelFormat = self.renderTarget.pixelFormat;
        self.convertPipeline = [[device newRenderPipelineStateWithDescriptor:desc
                                                                       error:&err] autorelease];
        [desc release];
        [lib release];
        if (!self.convertPipeline) {
            error_report("spice-display-metal: conversion pipeline: %s",
                         err.localizedDescription.UTF8String);
            self.convertPipelineFailed = YES;
        }
    }
    return self.convertPipeline;
}

/*
 * The rect is the guest's flush, in framebuffer coordinates.  The surface
 * holds the whole framebuffer, of which the client is told (through the
 * monitor config) which part to show, so each texel keeps its position.
 */
- (void)drawFrameAtRect:(CGRect)rect completion:(void (^)(void))completion
{
    @autoreleasepool {
        if (!self.scanoutTexture) {
            return;
        }

        id<MTLCommandBuffer> commandBuffer = [self.commandQueue commandBuffer];
        MTLPixelFormat srcFormat = self.scanoutTexture.pixelFormat;
        /* nothing has checked the guest's rect, and Metal does not clip a
         * copy or a scissor: keep it inside of both textures */
        NSUInteger tw = MIN(self.renderTarget.width, self.scanoutTexture.width);
        NSUInteger th = MIN(self.renderTarget.height, self.scanoutTexture.height);
        NSUInteger sx = MIN((NSUInteger)MAX(rect.origin.x, 0), tw);
        NSUInteger sy = MIN((NSUInteger)MAX(rect.origin.y, 0), th);
        NSUInteger sw = MIN((NSUInteger)MAX(rect.size.width, 0), tw - sx);
        NSUInteger sh = MIN((NSUInteger)MAX(rect.size.height, 0), th - sy);
        bool linear;

        if (!sw || !sh) {
            /* nothing to copy, the frame completes all the same */
        } else if (raw_copy_fourcc(srcFormat)) {
            id<MTLBlitCommandEncoder> blit = [commandBuffer blitCommandEncoder];
            MTLOrigin origin = MTLOriginMake(sx, sy, 0);
            MTLSize size = MTLSizeMake(sw, sh, 1);
            id<MTLTexture> source = self.scanoutTexture;

            if (srcFormat != self.renderTarget.pixelFormat) {
                /* the sRGB twin, and Metal wants equal formats */
                source = [[source newTextureViewWithPixelFormat:
                               self.renderTarget.pixelFormat] autorelease];
            }

            [blit copyFromTexture:source
                      sourceSlice:0
                      sourceLevel:0
                     sourceOrigin:origin
                       sourceSize:size
                        toTexture:self.renderTarget
                 destinationSlice:0
                 destinationLevel:0
                destinationOrigin:origin];

            [blit endEncoding];
        } else if (!convertible(srcFormat, &linear)) {
            error_report_once("spice-display-metal: cannot show a scanout of "
                              "Metal pixel format %lu",
                              (unsigned long)srcFormat);
        } else if ([self pipeline]) {
            MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
            pass.colorAttachments[0].texture = self.renderTarget;
            pass.colorAttachments[0].loadAction = MTLLoadActionLoad;
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc =
                [commandBuffer renderCommandEncoderWithDescriptor:pass];
            uint32_t isLinear = linear;
            [enc setRenderPipelineState:self.convertPipeline];
            [enc setScissorRect:(MTLScissorRect){ sx, sy, sw, sh }];
            [enc setFragmentTexture:self.scanoutTexture atIndex:0];
            [enc setFragmentBytes:&isLinear length:sizeof(isLinear) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding];
        }

        dispatch_group_t frames = self.frames;
        dispatch_group_enter(frames);
        [commandBuffer addCompletedHandler:^(id<MTLCommandBuffer> cb) {
            completion();
            dispatch_group_leave(frames);
        }];

        [commandBuffer commit];
    }
}

@end

uint32_t qemu_spice_display_metal_texture_fourcc(void *texture)
{
    id<MTLTexture> tex = (id<MTLTexture>)texture;

    return tex ? raw_copy_fourcc(tex.pixelFormat) : 0;
}

SpiceDisplayMetalContext qemu_spice_display_metal_create_context(IOSurfaceRef surface,
                                                                 uint32_t width,
                                                                 uint32_t height)
{
    id<MTLDevice> device = (id<MTLDevice>)qemu_egl_angle_native_device;

    if (!device) {
        return NULL;
    }

    return [[SpiceDisplayMetal alloc] initWithDevice:device
                                             surface:surface
                                               width:width
                                              height:height];
}

void qemu_spice_display_metal_destroy_context(SpiceDisplayMetalContext ctx)
{
    [(SpiceDisplayMetal *)ctx release];
}

void qemu_spice_display_metal_wait(SpiceDisplayMetalContext ctx)
{
    dispatch_group_wait([(SpiceDisplayMetal *)ctx frames], DISPATCH_TIME_FOREVER);
}

void qemu_spice_display_metal_scanout_texture(SpiceDisplayMetalContext ctx,
                                              MTLTexture_id tex)
{
    [(SpiceDisplayMetal *)ctx setScanoutTexture:(id<MTLTexture>)tex];
}

void qemu_spice_display_metal_scanout_disable(SpiceDisplayMetalContext ctx)
{
    [(SpiceDisplayMetal *)ctx setScanoutTexture:nil];
}

bool qemu_spice_display_metal_has_scanout(SpiceDisplayMetalContext ctx)
{
    return [(SpiceDisplayMetal *)ctx scanoutTexture] != nil;
}

void qemu_spice_display_metal_draw_frame(SpiceDisplayMetalContext ctx,
                                         uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                                         SpiceDisplayMetalCompletion completion,
                                         void *data)
{
    CGRect rect = CGRectMake(x, y, w, h);

    [(SpiceDisplayMetal *)ctx drawFrameAtRect:rect completion:^{
        completion(data);
    }];
}
