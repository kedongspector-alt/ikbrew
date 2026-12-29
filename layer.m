// SPDX-License-Identifier: GPL-3.0-or-later
// A program that shows something through Apple's window server (backboardd), the way an
// app's window does: it hands over layers, and the server draws and moves them. Each step
// is announced, so a log shows how far it came.
#import <Foundation/Foundation.h>
#import <QuartzCore/QuartzCore.h>
#include <dlfcn.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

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

        for (int second = 0; second < 40; second++) {
            sleep(1);
            if (second % 4 != 3) continue;
            @autoreleasepool {
                const CGFloat part = (second / 4) % 4 / 3.0;
                tile.backgroundColor = color(1.0 - 0.6 * part, 0.82, 0.38 + 0.5 * part);
                [CATransaction flush];
            }
        }
        say("done\n");
    }
    return 0;
}
