// SPDX-License-Identifier: GPL-3.0-or-later
// Tests glass.m on a Mac: a compositor with three surfaces, as iOS's window server is one.
#import <Foundation/Foundation.h>
#include <mach/mach.h>
#include <stdarg.h>
#include <unistd.h>
#include "ikernel.h"
#include "iokit.h"

@protocol SharedEvent <NSObject>
- (mach_port_t)eventPort;
@property uint64_t signaledValue;
- (BOOL)waitUntilSignaledValue:(uint64_t)value timeoutMS:(uint64_t)milliseconds;
@end

static int g_bad;
#define CHECK(x) do { if (!(x)) { printf("glass_test.m:%d: %s\n", __LINE__, #x); g_bad++; } } while (0)

void ik_log(const char *format, ...) {
    va_list list;
    va_start(list, format);
    vprintf(format, list);
    va_end(list);
}

enum { SURFACES = 3, SWAPS = 120 };
static id<SharedEvent> g_drawn[SURFACES], g_off[SURFACES];
static IOSurfaceRef g_surface[SURFACES];
static _Atomic int g_put;

static void put(IOSurfaceRef picture) { // in the swaps' order, and never before it is drawn
    const int swap = g_put++;
    CHECK(NSThread.isMainThread && IOSurfaceGetID(picture) == IOSurfaceGetID(g_surface[swap % SURFACES]));
    CHECK(swap >= SWAPS || g_drawn[swap % SURFACES].signaledValue >= (uint64_t)swap / SURFACES + 1);
}

static int refs(mach_port_t port) {
    mach_port_urefs_t count = 0;
    return mach_port_get_refs(mach_task_self(), port, MACH_PORT_RIGHT_SEND, &count) == KERN_SUCCESS ? (int)count : -1;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    Class cls = NSClassFromString(@"IOSurfaceSharedEvent");
    if (!cls) { printf("glass: no IOSurfaceSharedEvent here\n"); return 1; }
    for (int i = 0; i < SURFACES; i++) {
        g_drawn[i] = [cls new];
        g_off[i] = [cls new];
        g_surface[i] = IOSurfaceCreate((__bridge CFDictionaryRef)@{ (__bridge id)kIOSurfaceWidth: @16, (__bridge id)kIOSurfaceHeight: @16,
            (__bridge id)kIOSurfaceBytesPerElement: @4, (__bridge id)kIOSurfacePixelFormat: @((uint32_t)'BGRA') });
    }
    const int before = refs(g_drawn[0].eventPort);
    printf("glass: port 0x%x, %d refs\n", g_drawn[0].eventPort, before);
    __block int stuck = 0;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), ^{
        const CFAbsoluteTime begin = CFAbsoluteTimeGetCurrent();
        for (int n = 0; n < SWAPS; n++) {
            const int i = n % SURFACES;
            const uint64_t turn = (uint64_t)n / SURFACES + 1;
            // As the GPU does before it draws in a surface that was on the glass.
            if (turn > 1 && ![g_off[i] waitUntilSignaledValue:turn - 1 timeoutMS:2000]) stuck++;
            CHECK(turn == 1 || g_put >= n - 1); // the picture after it is up
            ik_swap swap = { (uint32_t)n + 1, IOSurfaceGetID(g_surface[i]), 1, 1,
                             { { g_drawn[i].eventPort, turn } }, { { g_off[i].eventPort, turn } } };
            ik_glass_swap(&swap, put);
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_MSEC), dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0),
                           ^{ g_drawn[i].signaledValue = turn; });
        }
        usleep(300000);
        printf("glass: %d swaps in %.2f s\n", SWAPS, CFAbsoluteTimeGetCurrent() - begin - 0.3);
        // Not an event, and no port at all: shown all the same.
        const int so_far = g_put;
        mach_port_t mine = MACH_PORT_NULL;
        mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &mine);
        mach_port_insert_right(mach_task_self(), mine, mine, MACH_MSG_TYPE_MAKE_SEND);
        ik_swap odd = { SWAPS + 1, IOSurfaceGetID(g_surface[SWAPS % SURFACES]), 2, 1, { { mine, 1 }, { 0x7777777, 1 } }, { { mine, 1 } } };
        ik_glass_swap(&odd, put);
        // No picture: its event is told at once.
        ik_swap empty = { SWAPS + 2, 0, 0, 1, { { 0, 0 } }, { { g_off[0].eventPort, 1000 } } };
        ik_glass_swap(&empty, put);
        CHECK([g_off[0] waitUntilSignaledValue:1000 timeoutMS:2000]);
        CHECK(g_put == so_far + 1);
        CHECK(refs(mine) == 1);
        dispatch_async(dispatch_get_main_queue(), ^{ CFRunLoopStop(CFRunLoopGetMain()); });
    });
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 60, false);
    CHECK(stuck == 0 && g_put == SWAPS + 1);
    printf("glass: %d refs after\n", refs(g_drawn[0].eventPort));
    CHECK(refs(g_drawn[0].eventPort) == before);
    printf("glass: %s\n", g_bad ? "FAILED" : "ok");
    return g_bad != 0;
}
