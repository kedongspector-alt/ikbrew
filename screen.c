// SPDX-License-Identifier: GPL-3.0-or-later
// Milestone 22 guest: a picture on the display, shown the way iOS's own backboardd does
// it: IOMobileFramebuffer finds the display through IOKit and is given IOSurfaces to
// show. Every step is announced, so a log shows how far it came.
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CGGeometry.h>
#include <IOSurface/IOSurfaceRef.h>
#include <dlfcn.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "display.h"

typedef struct display *display_ref;
static int (*get_main_display)(display_ref *);
static int (*get_display_size)(display_ref, CGSize *);
static int (*swap_begin)(display_ref, int *);
static int (*swap_set_layer)(display_ref, int, IOSurfaceRef, CGRect, CGRect, int);
static int (*swap_end)(display_ref);

static long call1(long number, const void *argument) {
    register long x16 __asm__("x16") = number;
    register long x0 __asm__("x0") = (long)argument;
    __asm__ volatile("svc #0x80" : "+r"(x0) : "r"(x16) : "memory", "cc");
    return x0;
}

static void say(const char *format, ...) {
    char line[256] = "screen: ";
    va_list args;
    va_start(args, format);
    vsnprintf(line + 8, sizeof line - 8, format, args);
    va_end(args);
    write(1, line, strlen(line));
}

static IOSurfaceRef new_surface(int width, int height) {
    int element = 4, format = 'BGRA';
    const void *keys[] = { kIOSurfaceWidth, kIOSurfaceHeight, kIOSurfaceBytesPerElement, kIOSurfacePixelFormat };
    const int *numbers[] = { &width, &height, &element, &format };
    const void *values[4];
    for (int i = 0; i < 4; i++) values[i] = CFNumberCreate(NULL, kCFNumberIntType, numbers[i]);
    CFDictionaryRef shape = CFDictionaryCreate(NULL, keys, values, 4, &kCFTypeDictionaryKeyCallBacks,
                                               &kCFTypeDictionaryValueCallBacks);
    IOSurfaceRef surface = IOSurfaceCreate(shape);
    CFRelease(shape);
    for (int i = 0; i < 4; i++) CFRelease(values[i]);
    return surface;
}

// Evening sky with a sun that goes round. The top left pixel never changes.
static void draw(IOSurfaceRef surface, int frame) {
    if (IOSurfaceLock(surface, 0, NULL) != 0) return;
    const int width = (int)IOSurfaceGetWidth(surface), height = (int)IOSurfaceGetHeight(surface);
    const size_t row = IOSurfaceGetBytesPerRow(surface);
    uint8_t *base = IOSurfaceGetBaseAddress(surface);
    const int radius = width / 6;
    // A path without sines: across and back, up and down at another pace.
    const int across = width - 2 * radius, down = height - 2 * radius;
    int x = (frame * (width / 100 + 1)) % (2 * across), y = (frame * (height / 160 + 1)) % (2 * down);
    x = radius + (x < across ? x : 2 * across - x);
    y = radius + (y < down ? y : 2 * down - y);
    for (int line = 0; line < height; line++) {
        uint32_t *to = (uint32_t *)(base + (size_t)line * row);
        const uint32_t part = (uint32_t)(line * 200 / height);
        const uint32_t sky = 0xFF000000u | (28 + part) << 16 | (23 + part / 3) << 8 | (64 + part / 4);
        for (int i = 0; i < width; i++) to[i] = sky;
        const int64_t off = line - y, left = (int64_t)radius * radius - off * off;
        if (left < 0) continue;
        int half = 0;
        while ((int64_t)(half + 1) * (half + 1) <= left) half++;
        for (int i = x - half; i < x + half; i++) to[i] = 0xFFFFD060u;
    }
    IOSurfaceUnlock(surface, 0, NULL);
}

int main(void) {
    static const char *const places[] = {
        "/System/Library/PrivateFrameworks/IOMobileFramebuffer.framework/IOMobileFramebuffer",
        "/System/Library/PrivateFrameworks/IOMobileFramebuffer.framework/Versions/A/IOMobileFramebuffer",
    };
    void *kit = NULL;
    for (int i = 0; i < 2 && !kit; i++) kit = dlopen(places[i], RTLD_LAZY);
    if (!kit) { say("no IOMobileFramebuffer: %s\n", dlerror()); return 1; }
    const struct { const char *name; void *to; } wanted[] = {
        { "IOMobileFramebufferGetMainDisplay", &get_main_display },
        { "IOMobileFramebufferGetDisplaySize", &get_display_size },
        { "IOMobileFramebufferSwapBegin", &swap_begin },
        { "IOMobileFramebufferSwapSetLayer", &swap_set_layer },
        { "IOMobileFramebufferSwapEnd", &swap_end },
    };
    for (size_t i = 0; i < sizeof wanted / sizeof *wanted; i++) {
        void *found = dlsym(kit, wanted[i].name);
        if (!found) { say("no %s\n", wanted[i].name); return 2; }
        memcpy(wanted[i].to, &found, sizeof found);
    }

    say("looking for the main display\n");
    display_ref display = NULL;
    int result = get_main_display(&display);
    if (result || !display) { say("no main display: 0x%x\n", result); return 3; }
    CGSize size = { 0, 0 };
    result = get_display_size(display, &size);
    say("size %d x %d (0x%x)\n", (int)size.width, (int)size.height, result);
    if (result || size.width < 100 || size.height < 100) return 4;

    IOSurfaceRef pictures[2];
    for (int i = 0; i < 2; i++) {
        pictures[i] = new_surface((int)size.width, (int)size.height);
        if (!pictures[i]) { say("no surface\n"); return 5; }
        say("surface 0x%x\n", IOSurfaceGetID(pictures[i]));
    }
    const CGRect all = { { 0, 0 }, size };
    for (int frame = 0;; frame++) {
        IOSurfaceRef picture = pictures[frame % 2];
        draw(picture, frame);
        int swap = 0;
        result = swap_begin(display, &swap);
        if (result) { say("frame %d: begin 0x%x\n", frame, result); return 6; }
        result = swap_set_layer(display, 0, picture, all, all, 0);
        if (result) { say("frame %d: layer 0x%x\n", frame, result); return 7; }
        result = swap_end(display);
        if (result) { say("frame %d: end 0x%x\n", frame, result); return 8; }
        if (frame == 0) say("the first picture is out\n");
        usleep(16000);
        int32_t point[2];
        if (call1(IK_CALL_INPUT, point) == IK_INPUT_QUIT) break;
    }
    say("done\n");
    return 0;
}
