/*
 * test-intclear-semantics.m - Live macOS Metal fixture validating integer render-target
 * clear semantics across 8/16/32-bit signed and unsigned formats with boundary doubles.
 */
#import "gm_live_fixture.h"
#include <stdio.h>

static int clear_and_read(id<MTLDevice> dev, id<MTLCommandQueue> q,
                          MTLPixelFormat pf, NSUInteger bpp, MTLClearColor cc, void *outPx) {
    id<MTLTexture> tex = gm_live_rt2d(dev, pf, 8, 8, 1);
    NSUInteger bpr = 256;
    id<MTLBuffer> rb = [dev newBufferWithLength:bpr * 8 options:MTLResourceStorageModeShared];

    id<MTLCommandBuffer> cb = [q commandBuffer];
    MTLRenderPassDescriptor *rp = gm_live_color_pass(tex, cc, nil);
    id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
    [re endEncoding];

    gm_live_encode_readback(cb, tex, 0, 8, 8, rb, bpr);

    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted || cb.error) return 1;
    memcpy(outPx, (const uint8_t *)rb.contents + 2 * bpr + 2 * bpp, bpp);
    return 0;
}

int main(void) {
    @autoreleasepool {
        id<MTLDevice> dev = gm_live_device();
        if (!dev) return 1;
        id<MTLCommandQueue> q = [dev newCommandQueue];

        uint8_t u8 = 0;
        if (clear_and_read(dev, q, MTLPixelFormatR8Uint, 1, MTLClearColorMake(300.0, 0, 0, 0), &u8) != 0 || u8 != 255u) {
            fprintf(stderr, "INTCLEAR_FAIL R8Uint max got=%u\n", u8);
            return 1;
        }
        if (clear_and_read(dev, q, MTLPixelFormatR8Uint, 1, MTLClearColorMake(-42.0, 0, 0, 0), &u8) != 0 || u8 != 0u) {
            fprintf(stderr, "INTCLEAR_FAIL R8Uint neg got=%u\n", u8);
            return 1;
        }

        int8_t s8 = 0;
        if (clear_and_read(dev, q, MTLPixelFormatR8Sint, 1, MTLClearColorMake(-200.0, 0, 0, 0), &s8) != 0 || s8 != -128) {
            fprintf(stderr, "INTCLEAR_FAIL R8Sint min got=%d\n", (int)s8);
            return 1;
        }

        uint16_t u16[4] = { 0 };
        if (clear_and_read(dev, q, MTLPixelFormatRGBA16Uint, 8, MTLClearColorMake(0.0, 1234.0, 65535.0, 99999.0), u16) != 0 ||
            u16[0] != 0u || u16[1] != 1234u || u16[2] != 65535u || u16[3] != 65535u) {
            fprintf(stderr, "INTCLEAR_FAIL RGBA16Uint got=(%u,%u,%u,%u)\n", u16[0], u16[1], u16[2], u16[3]);
            return 1;
        }

        int16_t s16[4] = { 0 };
        if (clear_and_read(dev, q, MTLPixelFormatRGBA16Sint, 8, MTLClearColorMake(-40000.0, -5.0, 42.0, 40000.0), s16) != 0 ||
            s16[0] != -32768 || s16[1] != -5 || s16[2] != 42 || s16[3] != 32767) {
            fprintf(stderr, "INTCLEAR_FAIL RGBA16Sint got=(%d,%d,%d,%d)\n", s16[0], s16[1], s16[2], s16[3]);
            return 1;
        }

        uint32_t u32 = 0;
        if (clear_and_read(dev, q, MTLPixelFormatR32Uint, 4, MTLClearColorMake(4294967295.0, 0, 0, 0), &u32) != 0 || u32 != 0xffffffffu) {
            fprintf(stderr, "INTCLEAR_FAIL R32Uint got=0x%x\n", u32);
            return 1;
        }

        int32_t s32 = 0;
        if (clear_and_read(dev, q, MTLPixelFormatR32Sint, 4, MTLClearColorMake(-2147483648.0, 0, 0, 0), &s32) != 0 || s32 != INT32_MIN) {
            fprintf(stderr, "INTCLEAR_FAIL R32Sint got=%d\n", s32);
            return 1;
        }
    }
    printf("INTCLEAR_SEMANTICS_PASS formats=6\n");
    return 0;
}
