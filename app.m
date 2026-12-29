// SPDX-License-Identifier: GPL-3.0-or-later
// The milestone 8 guest: Foundation objects, files in the guest's own folder,
// and a second thread. Plain write() for output, so each step is visible.
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#include <pthread.h>
#include <string.h>
#include <unistd.h>

static void say(const char *text) { write(1, text, strlen(text)); }

static void *worker(void *arg) {
    int *value = arg;
    *value = *value * 2;
    say("app: worker thread ran\n");
    return NULL;
}

int main(void) {
    @autoreleasepool {
        say("app: main\n");
        NSArray *words = @[ @"brewed", @"inside", @"an", @"app" ];
        NSString *line = [words componentsJoinedByString:@" "];
        say("app: foundation ");
        say(line.UTF8String);
        say("\n");

        NSError *error = nil;
        NSString *path = @"/data/notes.txt";
        if (![line writeToFile:path atomically:NO encoding:NSUTF8StringEncoding error:&error]) {
            say("app: write failed ");
            say(error.description.UTF8String);
            return 1;
        }
        NSString *back = [NSString stringWithContentsOfFile:path encoding:NSUTF8StringEncoding error:&error];
        if (![back isEqualToString:line]) { say("app: read back failed\n"); return 2; }
        say("app: file round trip ok\n");

        int value = 21;
        pthread_t thread;
        if (pthread_create(&thread, NULL, worker, &value) != 0) { say("app: no thread\n"); return 3; }
        pthread_join(thread, NULL);
        if (value != 42) { say("app: wrong value\n"); return 4; }
        // Grand Central Dispatch: ten blocks on a background queue, then wait.
        dispatch_group_t group = dispatch_group_create();
        dispatch_queue_t background = dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0);
        __block _Atomic int ran = 0;
        say("app: dispatching\n");
        for (int i = 0; i < 10; i++)
            dispatch_group_async(group, background, ^{ ran++; });
        if (dispatch_group_wait(group, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) != 0) {
            say("app: queue timed out\n");
            return 5;
        }
        if (ran != 10) { say("app: blocks missing\n"); return 6; }
        say("app: background queue ok\n");
        // Waiting for a turn on queues that others keep busy, one of them behind another.
        dispatch_queue_t outer = dispatch_queue_create("outer", NULL);
        dispatch_queue_t inner = dispatch_queue_create_with_target("inner", NULL, outer);
        dispatch_queue_t wide = dispatch_queue_create("wide", DISPATCH_QUEUE_CONCURRENT);
        __block int turns = 0;
        for (int i = 0; i < 300; i++) {
            const useconds_t busy = (useconds_t)(i % 4) * 150;
            dispatch_async(outer, ^{ if (busy) usleep(busy); });
            dispatch_async(inner, ^{ if (busy) usleep(busy / 2); });
            dispatch_async(wide, ^{ dispatch_sync(inner, ^{ turns++; }); });
            if (i % 3 == 0) dispatch_sync(outer, ^{ turns++; });
            else if (i % 3 == 1) dispatch_sync(inner, ^{ turns++; });
            else dispatch_async_and_wait(inner, ^{ turns++; });
        }
        dispatch_barrier_sync(wide, ^{});
        dispatch_sync(outer, ^{});
        if (turns != 600) { say("app: turns missing\n"); return 8; }
        say("app: waiting for a turn ok\n");
        // A block as a method: needs the one library outside the shared cache.
        SEL twice = sel_registerName("twice:");
        IMP code = imp_implementationWithBlock(^int(id me, int number) { (void)me; return number * 2; });
        class_addMethod(NSObject.class, twice, code, "i@:i");
        NSObject *object = [NSObject new];
        if (((int (*)(id, SEL, int))code)(object, twice, 21) != 42) { say("app: block method wrong\n"); return 7; }
        say("app: block as a method ok\n");
        say("app: all checks passed\n");
    }
    return 0;
}
