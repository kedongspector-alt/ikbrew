// SPDX-License-Identifier: GPL-3.0-or-later
// Milestone 18 guest: a turning triangle drawn by the GPU with Apple's Metal.
// It renders into a texture and copies that to the guest's screen. Every step is
// announced, so a log shows how far the driver came.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <math.h>
#include <string.h>
#include <unistd.h>
#include "display.h"

static long call1(long number, const void *argument) {
    register long x16 __asm__("x16") = number;
    register long x0 __asm__("x0") = (long)argument;
    __asm__ volatile("svc #0x80" : "+r"(x0) : "r"(x16) : "memory", "cc");
    return x0;
}

static void say(NSString *text) {
    const char *line = [[@"metal: " stringByAppendingString:text] UTF8String];
    write(1, line, strlen(line));
}

static NSString *const kShaders = @
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "struct Corner { float4 at [[position]]; float3 color; };\n"
    "vertex Corner corner(uint i [[vertex_id]], constant float2 &turn [[buffer(0)]]) {\n"
    "    float a = turn.x + float(i) * 2.0943951;\n"
    "    float3 colors[3] = { float3(1.0, 0.45, 0.55), float3(0.45, 0.8, 1.0), float3(1.0, 0.8, 0.35) };\n"
    "    Corner c;\n"
    "    c.at = float4(0.8 * sin(a), 0.8 * cos(a) * turn.y, 0, 1);\n"
    "    c.color = colors[i];\n"
    "    return c;\n"
    "}\n"
    "fragment float4 fill(Corner c [[stage_in]]) { return float4(c.color, 1); }\n";

int main(void) {
    @autoreleasepool {
        int32_t size[2] = { 0, 0 };
        void *pixels = (void *)call1(IK_CALL_SCREEN, size);
        if (!pixels || size[0] <= 0) { say(@"no screen\n"); return 1; }

        say(@"looking for the GPU\n");
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device) { say(@"no GPU found\n"); return 2; }
        say([NSString stringWithFormat:@"GPU: %@\n", device.name]);
        id<MTLCommandQueue> queue = [device newCommandQueue];
        if (!queue) { say(@"no command queue\n"); return 3; }

        // First something that needs no shader: fill a texture with a color.
        MTLTextureDescriptor *shape =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                               width:(NSUInteger)size[0]
                                                              height:(NSUInteger)size[1]
                                                           mipmapped:NO];
        shape.usage = MTLTextureUsageRenderTarget;
        shape.storageMode = MTLStorageModeShared;
        id<MTLTexture> target = [device newTextureWithDescriptor:shape];
        if (!target) { say(@"no texture\n"); return 4; }
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(0.11, 0.09, 0.12, 1);
        MTLRegion all = MTLRegionMake2D(0, 0, (NSUInteger)size[0], (NSUInteger)size[1]);

        say(@"asking the GPU to fill the screen\n");
        id<MTLCommandBuffer> work = [queue commandBuffer];
        [[work renderCommandEncoderWithDescriptor:pass] endEncoding];
        [work commit];
        [work waitUntilCompleted];
        if (work.status != MTLCommandBufferStatusCompleted) {
            say([NSString stringWithFormat:@"the GPU refused: %@\n", work.error]);
            return 5;
        }
        [target getBytes:pixels bytesPerRow:(NSUInteger)size[0] * 4 fromRegion:all mipmapLevel:0];
        const uint8_t *first = pixels;
        say([NSString stringWithFormat:@"the GPU drew: first pixel %d %d %d (28 23 31 expected)\n",
             first[0], first[1], first[2]]);
        call1(IK_CALL_PRESENT, 0);

        say(@"compiling shaders\n");
        NSError *error = nil;
        id<MTLLibrary> library = [device newLibraryWithSource:kShaders options:nil error:&error];
        if (!library) { say([NSString stringWithFormat:@"no shaders: %@\n", error]); return 6; }
        MTLRenderPipelineDescriptor *plan = [MTLRenderPipelineDescriptor new];
        plan.vertexFunction = [library newFunctionWithName:@"corner"];
        plan.fragmentFunction = [library newFunctionWithName:@"fill"];
        plan.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pipeline = [device newRenderPipelineStateWithDescriptor:plan error:&error];
        if (!pipeline) { say([NSString stringWithFormat:@"no pipeline: %@\n", error]); return 7; }

        say(@"drawing the triangle\n");
        for (int frame = 0;; frame++) {
            @autoreleasepool {
                float turn[2] = { frame * 0.03f, (float)size[0] / size[1] };
                work = [queue commandBuffer];
                id<MTLRenderCommandEncoder> draw = [work renderCommandEncoderWithDescriptor:pass];
                [draw setRenderPipelineState:pipeline];
                [draw setVertexBytes:turn length:sizeof turn atIndex:0];
                [draw drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [draw endEncoding];
                [work commit];
                [work waitUntilCompleted];
                if (work.status != MTLCommandBufferStatusCompleted) {
                    say([NSString stringWithFormat:@"frame %d failed: %@\n", frame, work.error]);
                    return 8;
                }
                [target getBytes:pixels bytesPerRow:(NSUInteger)size[0] * 4 fromRegion:all mipmapLevel:0];
                if (frame == 0) {
                    const uint8_t *middle = (const uint8_t *)pixels + (size[1] / 2 * size[0] + size[0] / 2) * 4;
                    say([NSString stringWithFormat:@"triangle on screen: middle pixel %d %d %d\n",
                         middle[0], middle[1], middle[2]]);
                }
                call1(IK_CALL_PRESENT, 0);
            }
            int32_t point[2];
            if (call1(IK_CALL_INPUT, point) == IK_INPUT_QUIT) break;
        }
        say(@"done\n");
    }
    return 0;
}
