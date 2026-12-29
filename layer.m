// SPDX-License-Identifier: GPL-3.0-or-later
// A program that shows something through Apple's window server (backboardd), the way an
// app's window does: it hands over layers, and the server draws and moves them. Each step
// is announced, so a log shows how far it came.
#import <Foundation/Foundation.h>
#import <QuartzCore/QuartzCore.h>
#import <IOSurface/IOSurfaceRef.h>
#include <dlfcn.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "display.h"

@interface CAContext : NSObject // private, in QuartzCore
+ (instancetype)remoteContextWithOptions:(NSDictionary *)options;
@property (strong) CALayer *layer;
@property (readonly) uint32_t contextId;
@property float level;
@end

@interface CADisplay : NSObject // the same
+ (instancetype)mainDisplay;
@property (readonly) CGRect bounds;
@property (readonly) NSString *name;
@end

static void say(const char *format, ...) {
    char line[256] = "layer: ";
    va_list args;
    va_start(args, format);
    vsnprintf(line + 7, sizeof line - 7, format, args);
    va_end(args);
    write(1, line, strlen(line));
}

static CGColorRef color(CGFloat red, CGFloat green, CGFloat blue) {
    CGColorSpaceRef space = CGColorSpaceCreateDeviceRGB();
    const CGFloat parts[4] = { red, green, blue, 1 };
    CGColorRef made = CGColorCreate(space, parts);
    CGColorSpaceRelease(space);
    return (CGColorRef)CFAutorelease(made);
}

static void set_option(NSMutableDictionary *options, const char *name, id value) {
    void *const *key = dlsym(RTLD_DEFAULT, name);
    if (key && *key && value) options[(__bridge NSString *)*key] = value;
    else say("no option %s\n", name);
}

static long call1(long number, long argument) {
    register long x16 __asm__("x16") = number;
    register long x0 __asm__("x0") = argument;
    __asm__ volatile("svc #0x80" : "+r"(x0) : "r"(x16) : "memory", "cc");
    return x0;
}

static IOSurfaceRef new_surface(int width, int height) {
    NSDictionary *shape = @{ (__bridge id)kIOSurfaceWidth: @(width), (__bridge id)kIOSurfaceHeight: @(height),
                             (__bridge id)kIOSurfaceBytesPerElement: @4, (__bridge id)kIOSurfacePixelFormat: @((uint32_t)'BGRA') };
    return IOSurfaceCreate((__bridge CFDictionaryRef)shape);
}

static uint32_t pixel(IOSurfaceRef surface, int x, int y) {
    IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL);
    const uint8_t *base = IOSurfaceGetBaseAddress(surface);
    const uint32_t value = *(const uint32_t *)(base + (size_t)y * IOSurfaceGetBytesPerRow(surface) + (size_t)x * 4);
    IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL);
    return value;
}

@interface BKSDefaults : NSObject // private, in BackBoardServices
+ (id)localDefaults;
@end
@protocol BootLogoSetting
@property BOOL hideAppleLogoOnLaunch;
@end

// Until SpringBoard has started, backboardd keeps the screen as it is, for the Apple logo
// that iOS boots with. Brew writes its setting to do without; here it is set by its owner,
// under the right name whatever that is. It counts from backboardd's next start on.
static void do_without_logo(void) {
    dlopen("/System/Library/PrivateFrameworks/BackBoardServices.framework/BackBoardServices", RTLD_LAZY);
    id<BootLogoSetting> settings = [NSClassFromString(@"BKSDefaults") localDefaults];
    if (![(id)settings respondsToSelector:@selector(setHideAppleLogoOnLaunch:)]) { say("no setting for the boot logo\n"); return; }
    say("the boot logo was %s\n", settings.hideAppleLogoOnLaunch ? "off" : "on");
    settings.hideAppleLogoOnLaunch = YES;
}

int main(void) {
    @autoreleasepool {
        say("looking for the display\n");
        CADisplay *display = [NSClassFromString(@"CADisplay") mainDisplay];
        if (!display) { say("the window server has no display\n"); return 1; }
        CGRect all = display.bounds;
        say("display %s, %d x %d\n", display.name.UTF8String ?: "?", (int)all.size.width, (int)all.size.height);
        if (all.size.width < 100) return 2;

        NSMutableDictionary *options = [NSMutableDictionary new];
        set_option(options, "kCAContextDisplayable", @YES);
        set_option(options, "kCAContextDisplayName", display.name);
        CAContext *context = [NSClassFromString(@"CAContext") remoteContextWithOptions:options];
        if (!context) { say("no context\n"); return 3; }
        say("context 0x%x\n", context.contextId);

        CAGradientLayer *sky = [CAGradientLayer layer];
        sky.frame = all;
        sky.colors = @[ (__bridge id)color(0.10, 0.08, 0.20), (__bridge id)color(0.75, 0.35, 0.30) ];
        const CGFloat width = all.size.width, height = all.size.height, side = width / 3;
        CALayer *tile = [CALayer layer];
        tile.bounds = CGRectMake(0, 0, side, side);
        tile.position = CGPointMake(width / 2, height / 2);
        tile.cornerRadius = side / 4;
        tile.backgroundColor = color(1.0, 0.82, 0.38);
        [sky addSublayer:tile];

        // The server moves it on its own from here on.
        CABasicAnimation *up = [CABasicAnimation animationWithKeyPath:@"position.y"];
        up.fromValue = @(height * 0.25);
        up.toValue = @(height * 0.75);
        up.duration = 2;
        up.autoreverses = YES;
        up.repeatCount = HUGE_VALF;
        up.timingFunction = [CAMediaTimingFunction functionWithName:kCAMediaTimingFunctionEaseInEaseOut];
        [tile addAnimation:up forKey:@"up"];
        CABasicAnimation *turn = [CABasicAnimation animationWithKeyPath:@"transform.rotation.z"];
        turn.toValue = @(2 * M_PI);
        turn.duration = 5;
        turn.repeatCount = HUGE_VALF;
        [tile addAnimation:turn forKey:@"turn"];

        context.level = 1;
        context.layer = sky;
        [CATransaction flush];
        say("handed over to the window server\n");

        sleep(2);
        say("the server has shown %ld pictures\n", call1(IK_CALL_SHOW, 0));

        // The server can also be asked for a picture of the display, as for a screenshot.
        void (*render)(mach_port_t, CFStringRef, IOSurfaceRef, int, int) = dlsym(RTLD_DEFAULT, "CARenderServerRenderDisplay");
        const int w = (int)width, h = (int)height;
        IOSurfaceRef pictures[3] = { new_surface(w, h), new_surface(w, h), new_surface(w, h) };
        CFStringRef screen = (__bridge CFStringRef)(display.name ?: @"LCD");
        if (!render || !pictures[0] || !pictures[1] || !pictures[2]) { say("no way to ask for a picture\n"); render = NULL; }
        else {
            say("asking the server for a picture\n");
            render(MACH_PORT_NULL, screen, pictures[0], 0, 0);
            usleep(300000); // the GPU may still be at it
            say("it drew: corner %08x, middle %08x, foot %08x\n", pixel(pictures[0], 4, 4),
                pixel(pictures[0], w / 2, h / 2), pixel(pictures[0], w / 2, h - 4));
        }
        do_without_logo();
        sleep(1);
        say("the server has shown %ld pictures\n", call1(IK_CALL_SHOW, 0));

        const CFTimeInterval begin = CACurrentMediaTime();
        long shown = 0;
        for (int frame = 0; CACurrentMediaTime() < begin + 38; frame++) {
            @autoreleasepool {
                shown = call1(IK_CALL_SHOW, 0);
                if (shown > 0 || !render) usleep(100000); // it does so by itself
                else {
                    // The one before is finished by now; this one may not be.
                    render(MACH_PORT_NULL, screen, pictures[frame % 3], 0, 0);
                    IOSurfaceRef ready = pictures[(frame + 2) % 3];
                    if (frame) call1(IK_CALL_SHOW, (long)IOSurfaceGetID(ready));
                    usleep(20000);
                    static int second = -1;
                    const int now = (int)(CACurrentMediaTime() - begin);
                    if (frame && now != second) {
                        second = now;
                        say("%d s, picture %d: corner %08x, middle %08x, foot %08x\n", now, frame, pixel(ready, 4, 4),
                            pixel(ready, w / 2, h / 2), pixel(ready, w / 2, h - 4));
                    }
                }
                const int step = (int)((CACurrentMediaTime() - begin) / 4) % 4;
                static int last = -1;
                if (step == last) continue;
                last = step;
                tile.backgroundColor = color(1.0 - 0.2 * step, 0.82, 0.38 + 0.16 * step);
                [CATransaction flush];
                say("frame %d, the server has shown %ld\n", frame, shown);
            }
        }
        say("done\n");
    }
    return 0;
}
