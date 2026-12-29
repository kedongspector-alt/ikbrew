// SPDX-License-Identifier: GPL-3.0-or-later
// The display's side of a swap. The compositor gives the display a surface before the GPU
// has drawn the picture in it, with an event that says when it has; and it draws in that
// surface again only once another event says that the picture is off the glass. In a phone
// the framebuffer's driver takes care of both. Here Brew does, in the swaps' order.
// (How the events are used was found out by iDroid.)
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurfaceRef.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <unistd.h>
#include "ikernel.h"
#include "iokit.h"

// IOSurfaceSharedEvent, of IOSurface.framework, is in no public header.
@protocol SharedEvent <NSObject>
- (id)initWithMachPort:(mach_port_t)port;
- (mach_port_t)eventPort;
@property uint64_t signaledValue;
- (BOOL)waitUntilSignaledValue:(uint64_t)value timeoutMS:(uint64_t)milliseconds;
@end

@interface GlassEvent : NSObject {
@public
    id<SharedEvent> event;
    uint64_t value;
}
@end
@implementation GlassEvent
@end

enum { DRAWN_WITHIN_MS = 1000, OFF_WITHIN_MS = 40 };

static double now_ms(void) {
    static mach_timebase_info_data_t base;
    if (!base.denom) mach_timebase_info(&base);
    return (double)mach_absolute_time() * base.numer / base.denom / 1e6;
}

// The events of a swap. The guest may give up its ports right after it, so they are looked up at once.
static NSArray<GlassEvent *> *events_of(const ik_swap_event *from, int count) {
    NSMutableArray *all = [NSMutableArray array];
    Class cls = NSClassFromString(@"IOSurfaceSharedEvent");
    static int complaints;
    for (int i = 0; i < count; i++) {
        mach_port_type_t rights = 0;
        natural_t kind = 0;
        mach_vm_address_t object = 0;
        const mach_port_t port = from[i].port;
        // Only something in the kernel is an event; anybody else might never answer.
        const bool sound = mach_port_type(mach_task_self(), port, &rights) == KERN_SUCCESS && (rights & MACH_PORT_TYPE_SEND) &&
            (mach_port_kobject(mach_task_self(), port, &kind, &object) != KERN_SUCCESS || kind != 0);
        GlassEvent *one = [GlassEvent new];
        if (sound && [cls instancesRespondToSelector:@selector(initWithMachPort:)])
            one->event = [(id<SharedEvent>)[cls alloc] initWithMachPort:port];
        one->value = from[i].value;
        if (one->event) [all addObject:one];
        else if (complaints++ < 5) ik_log("  display: port 0x%x is no event (rights 0x%x, kind %u)\n", port, rights, kind);
    }
    return all;
}

static void signal_all(NSArray<GlassEvent *> *events) {
    for (GlassEvent *one in events)
        if (one->event.signaledValue < one->value) one->event.signaledValue = one->value;
}

void ik_glass_swap(const ik_swap *swap, void (*put)(IOSurfaceRef picture)) {
    static dispatch_queue_t coming, going; // to the glass, and off it
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        dispatch_queue_attr_t quick = dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0);
        quick = dispatch_queue_attr_make_with_autorelease_frequency(quick, DISPATCH_AUTORELEASE_FREQUENCY_WORK_ITEM);
        coming = dispatch_queue_create("glass.coming", quick);
        going = dispatch_queue_create("glass.going", quick);
    });
    @autoreleasepool {
        NSArray<GlassEvent *> *drawn = events_of(swap->waits, swap->wait_count);
        NSArray<GlassEvent *> *off = events_of(swap->signals, swap->signal_count);
        IOSurfaceRef surface = swap->surface ? IOSurfaceLookup(swap->surface) : NULL;
        if (swap->surface && !surface) ik_log("  display: there is no surface 0x%x\n", swap->surface);
        id picture = CFBridgingRelease(surface);
        const double given = now_ms();
        const uint32_t number = swap->number;
        dispatch_async(coming, ^{
            // What is on the glass, and whom to tell once it is not. Only this queue uses these.
            static id shown;
            static NSArray<GlassEvent *> *shown_off;
            static int count, late;
            static double wait_total, off_total; // about: the other queue adds to the second
            for (GlassEvent *one in drawn)
                if (![one->event waitUntilSignaledValue:one->value timeoutMS:DRAWN_WITHIN_MS] && late++ < 5)
                    ik_log("  display: swap %u is not drawn after %d ms (%llu of %llu)\n", number, DRAWN_WITHIN_MS,
                           one->event.signaledValue, one->value);
            const double drawn_at = now_ms();
            wait_total += drawn_at - given;
            if (!picture) { signal_all(off); return; } // nothing of it was ever on the glass
            dispatch_sync(dispatch_get_main_queue(), ^{ put((__bridge IOSurfaceRef)picture); });
            id before = shown;
            NSArray<GlassEvent *> *before_off = shown_off;
            shown = picture;
            shown_off = off;
            const double put_at = now_ms();
            dispatch_async(going, ^{
                // iOS holds on to a surface while it is on the real screen.
                IOSurfaceRef old = (__bridge IOSurfaceRef)before;
                while (old && IOSurfaceGetID(old) != IOSurfaceGetID((__bridge IOSurfaceRef)picture) && IOSurfaceIsInUse(old) &&
                       now_ms() < put_at + OFF_WITHIN_MS)
                    usleep(500);
                signal_all(before_off);
                const double took = now_ms() - put_at;
                off_total += took;
                static int told;
                if (before && told++ < 20)
                    ik_log("  display: the one before swap %u is off after %.1f ms (%llu)\n", number, took,
                           before_off.count ? before_off[0]->event.signaledValue : 0);
            });
            if (++count <= 20)
                ik_log("  display: swap %u is drawn after %.1f ms, up after %.1f ms\n", number, drawn_at - given, put_at - given);
            if (count % 300 == 0)
                ik_log("  display: %d swaps; %.1f ms until drawn, %.1f ms until the one before is off, %d late\n", count,
                       wait_total / count, off_total / count, late);
        });
    }
}
