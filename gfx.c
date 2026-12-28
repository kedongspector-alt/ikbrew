// SPDX-License-Identifier: GPL-3.0-or-later
// Milestone 10 guest: balls bouncing on a screen, drawn with CoreGraphics.
// Tap to add one. Runs until the host asks it to quit.
#include <CoreGraphics/CoreGraphics.h>
#include <string.h>
#include <unistd.h>
#include "display.h"

static long call1(long number, const void *argument) {
    register long x16 __asm__("x16") = number;
    register long x0 __asm__("x0") = (long)argument;
    __asm__ volatile("svc #0x80" : "+r"(x0) : "r"(x16) : "memory", "cc");
    return x0;
}

static void say(const char *text) { write(1, text, strlen(text)); }

#define MAX_BALLS 40
static struct { CGFloat x, y, vx, vy, r, red, green, blue; } balls[MAX_BALLS];
static int ball_count;

static void add_ball(CGFloat x, CGFloat y) {
    static const CGFloat colors[][3] = { { 1.0, 0.45, 0.55 }, { 0.45, 0.8, 1.0 }, { 1.0, 0.8, 0.35 },
                                         { 0.55, 0.9, 0.55 }, { 0.75, 0.6, 1.0 } };
    int n = ball_count % MAX_BALLS, c = ball_count % 5;
    balls[n].x = x;
    balls[n].y = y;
    balls[n].vx = 2 + ball_count % 4;
    balls[n].vy = 3 + ball_count % 3;
    balls[n].r = 18 + (ball_count * 7) % 22;
    balls[n].red = colors[c][0];
    balls[n].green = colors[c][1];
    balls[n].blue = colors[c][2];
    ball_count++;
}

int main(void) {
    int32_t size[2] = { 0, 0 };
    void *pixels = (void *)call1(IK_CALL_SCREEN, size);
    if (!pixels || size[0] <= 0) { say("gfx: no screen\n"); return 1; }
    CGColorSpaceRef space = CGColorSpaceCreateDeviceRGB();
    CGContextRef context = CGBitmapContextCreate(pixels, size[0], size[1], 8, size[0] * 4, space,
                                                 kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
    if (!context) { say("gfx: no drawing context\n"); return 2; }
    say("gfx: drawing\n");
    add_ball(100, 500);
    add_ball(250, 300);
    add_ball(180, 120);

    for (;;) {
        CGContextSetRGBFillColor(context, 0.11, 0.09, 0.12, 1);
        CGContextFillRect(context, CGRectMake(0, 0, size[0], size[1]));
        int live = ball_count < MAX_BALLS ? ball_count : MAX_BALLS;
        for (int i = 0; i < live; i++) {
            balls[i].x += balls[i].vx;
            balls[i].y += balls[i].vy;
            if (balls[i].x < balls[i].r || balls[i].x > size[0] - balls[i].r) balls[i].vx = -balls[i].vx;
            if (balls[i].y < balls[i].r || balls[i].y > size[1] - balls[i].r) balls[i].vy = -balls[i].vy;
            CGContextSetRGBFillColor(context, balls[i].red, balls[i].green, balls[i].blue, 1);
            CGContextFillEllipseInRect(context, CGRectMake(balls[i].x - balls[i].r, balls[i].y - balls[i].r,
                                                           balls[i].r * 2, balls[i].r * 2));
        }
        call1(IK_CALL_PRESENT, 0);

        int32_t point[2];
        long input = call1(IK_CALL_INPUT, point);
        if (input == IK_INPUT_QUIT) break;
        // CoreGraphics counts y from the bottom.
        if (input == IK_INPUT_TAP) add_ball(point[0], size[1] - point[1]);
    }
    say("gfx: done\n");
    return 0;
}
