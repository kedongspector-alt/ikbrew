// SPDX-License-Identifier: GPL-3.0-or-later
// The milestone 8 guest: Foundation objects, files in the guest's own folder,
// and a second thread. Plain write() for output, so each step is visible.
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <os/lock.h>
#include <poll.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

static void say(const char *text) { write(1, text, strlen(text)); }

static void *worker(void *arg) {
    int *value = arg;
    *value = *value * 2;
    say("app: worker thread ran\n");
    return NULL;
}

// The two ways to set a kernel timer: at a time, and at a time with some room.
// 0: a message came once it was up. The calls are in no public header.
static int timer_fires(bool with_room) {
    mach_port_t (*create)(void) = dlsym(RTLD_DEFAULT, "mk_timer_create");
    kern_return_t (*arm)(mach_port_t, uint64_t) = dlsym(RTLD_DEFAULT, "mk_timer_arm");
    kern_return_t (*arm_leeway)(mach_port_t, uint64_t, uint64_t, uint64_t) = dlsym(RTLD_DEFAULT, "mk_timer_arm_leeway");
    kern_return_t (*destroy)(mach_port_t) = dlsym(RTLD_DEFAULT, "mk_timer_destroy");
    if (!create || !destroy || !(with_room ? (void *)arm_leeway : (void *)arm)) return 1;
    mach_timebase_info_data_t base;
    mach_timebase_info(&base);
    const uint64_t up = mach_absolute_time() + 20 * NSEC_PER_MSEC * base.denom / base.numer;
    const mach_port_t timer = create();
    if (!timer) return 2;
    const kern_return_t set = with_room ? arm_leeway(timer, 1, up, 0) : arm(timer, up);
    struct { mach_msg_header_t header; uint8_t rest[256]; } news = { 0 };
    const kern_return_t came = set ? set : mach_msg(&news.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof news, timer, 3000, MACH_PORT_NULL);
    const bool early = mach_absolute_time() < up;
    destroy(timer);
    return set ? 3 : came ? 4 : early ? 5 : 0;
}

// The kernel's own answer to "what time is it", with the clock's count at that moment.
// Libraries only ask for it when the time on iOS's shared page is too old. 0: both are right.
static int time_with_count(void) {
    struct timeval now = { 0 };
    uint64_t count = 0;
    const uint64_t before = mach_absolute_time();
    register long x16 __asm__("x16") = 116;
    register long x0 __asm__("x0") = (long)&now;
    register long x1 __asm__("x1") = 0;
    register long x2 __asm__("x2") = (long)&count;
    __asm__ volatile("svc #0x80" : "+r"(x0), "+r"(x1) : "r"(x16), "r"(x2) : "memory", "cc");
    if (x0) return 1;
    if (count < before || count > mach_absolute_time()) return 2;
    const time_t other = time(NULL);
    return now.tv_sec < other - 2 || now.tv_sec > other + 2 ? 3 : 0;
}

// Calls that SpringBoard's start needs. 0: all of them do what they should.
static int files_and_waiting(void) {
    char seen[8] = "";
    int fd = open("/data/shared.bin", O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0 || ftruncate(fd, 0x4000)) return 1;
    if (pwrite(fd, "written", 7, 100) != 7) return 2;
    char *at = mmap(NULL, 0x4000, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (at == MAP_FAILED || memcmp(at + 100, "written", 7) != 0) return 3;
    memcpy(at + 200, "changed", 7); // a shared mapping is the file
    if (msync(at, 0x4000, MS_SYNC)) return 4;
    if (pread(fd, seen, 7, 200) != 7 || memcmp(seen, "changed", 7) != 0) return 5;
    char left[3], right[4];
    struct iovec parts[2] = { { left, sizeof left }, { right, sizeof right } };
    if (lseek(fd, 100, SEEK_SET) != 100 || readv(fd, parts, 2) != 7 || memcmp(left, "wri", 3) != 0 || memcmp(right, "tten", 4) != 0) return 6;
    if (pathconf("/data/shared.bin", _PC_NAME_MAX) != 255) return 7;
    int again = open("/data/shared.bin", O_RDWR);
    if (again < 0 || flock(fd, LOCK_EX) || flock(again, LOCK_EX | LOCK_NB) != -1 || errno != EWOULDBLOCK) return 8;
    if (flock(fd, LOCK_UN) || flock(again, LOCK_EX | LOCK_NB) || flock(again, LOCK_UN)) return 9; // or it is in the way below
    // SQLite asks who has a part of a file locked, and must hear "nobody" if that is so.
    struct flock part = { .l_start = 120, .l_len = 1, .l_type = F_WRLCK, .l_whence = SEEK_SET };
    if (fcntl(fd, 92 /* F_OFD_GETLK */, &part) || part.l_type != F_UNLCK) return 19;
    part.l_type = F_WRLCK;
    if (fcntl(fd, 90 /* F_OFD_SETLK */, &part)) return 20;
    if (fcntl(again, 92, &part) || part.l_type != F_WRLCK) return 21; // now this one has it
    part.l_type = F_UNLCK;
    if (fcntl(fd, 90, &part)) return 22;
    if (access("//data//shared.bin", R_OK)) return 23;
    // More than one bite: iOS moves all of it at once, and programs rely on that.
    static uint8_t much[300000], same[300000];
    for (size_t i = 0; i < sizeof much; i++) much[i] = (uint8_t)(i * 7 + i / 256);
    int large = open("/data/large.bin", O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (large < 0 || write(large, much, sizeof much) != sizeof much || lseek(large, 0, SEEK_SET)) return 25;
    if (read(large, same, sizeof same) != sizeof same || memcmp(much, same, sizeof much) != 0) return 26;
    if (pwrite(large, much, 200000, 1000) != 200000 || pread(large, same, 200000, 1000) != 200000 || memcmp(much, same, 200000) != 0) return 27;
    if (read(large, same, 10) != 0 || pread(large, same, sizeof same, 100000) != 200000) return 28; // the end is still the end
    int two[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, two)) return 10;
    struct pollfd wait = { two[0], POLLIN, 0 };
    if (poll(&wait, 1, 10) != 0) return 11;
    if (write(two[1], "hi", 2) != 2 || poll(&wait, 1, 3000) != 1 || !(wait.revents & POLLIN) || read(two[0], seen, 2) != 2) return 12;
    // Seen from inside another program, a file is a port first.
    int (*make_port)(int, mach_port_t *) = dlsym(RTLD_DEFAULT, "fileport_makeport");
    int (*make_file)(mach_port_t) = dlsym(RTLD_DEFAULT, "fileport_makefd");
    mach_port_t port = MACH_PORT_NULL;
    if (!make_port || !make_file || make_port(fd, &port) || !port) return 13;
    const int back = make_file(port);
    memset(seen, 0, sizeof seen);
    if (back < 0 || pread(back, seen, 7, 200) != 7 || memcmp(seen, "changed", 7) != 0) return 14;
    if (sem_open("brew.none", 0) != SEM_FAILED || errno != ENOENT) return 15;
    sem_t *turn = sem_open("brew.turn", O_CREAT | O_EXCL, 0600, 1);
    if (turn == SEM_FAILED || sem_wait(turn) || sem_trywait(turn) != -1 || errno != EAGAIN) return 16;
    if (sem_post(turn) || sem_wait(turn) || sem_close(turn) || sem_unlink("brew.turn")) return 17;
    // UIKit has one for its pictures, of this kind, and does not go on without.
    int (*make_interval)(void **, uint32_t) = dlsym(RTLD_DEFAULT, "work_interval_create");
    void *interval = NULL;
    if (!make_interval || make_interval(&interval, 0x30000000) || !interval) return 18;
    return 0;
}

// How long the things take that every library does all the time.
static void tell_speed(void) {
    static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
    static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
    void *page = mmap(NULL, (size_t)getpagesize(), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    enum { ROUNDS = 20000, CALLS = 2000 };
    uint64_t at[7];
    struct stat about;
    at[0] = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    for (int i = 0; i < ROUNDS; i++) { os_unfair_lock_lock(&lock); os_unfair_lock_unlock(&lock); }
    at[1] = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    for (int i = 0; i < ROUNDS; i++) { pthread_mutex_lock(&mutex); pthread_mutex_unlock(&mutex); }
    at[2] = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    for (int i = 0; i < ROUNDS; i++) { void *volatile block = malloc(64); free(block); }
    at[3] = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    for (int i = 0; i < ROUNDS; i++) @autoreleasepool { (void)[NSMutableArray arrayWithCapacity:1]; }
    at[4] = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    for (int i = 0; i < CALLS; i++) madvise(page, (size_t)getpagesize(), MADV_NORMAL);
    at[5] = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    for (int i = 0; i < CALLS; i++)
        stat("/System/Library/PrivateFrameworks/BrewTest.framework/PlugIns/BrewTestExtension.appex/en.lproj/InfoPlist.strings", &about);
    at[6] = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    munmap(page, (size_t)getpagesize());
    char line[256];
    snprintf(line, sizeof line, "app: speed: lock %llu ns, mutex %llu ns, malloc %llu ns, autoreleased array %llu ns, system call %llu ns, file check %llu ns\n",
             (at[1] - at[0]) / ROUNDS, (at[2] - at[1]) / ROUNDS, (at[3] - at[2]) / ROUNDS, (at[4] - at[3]) / ROUNDS, (at[5] - at[4]) / CALLS, (at[6] - at[5]) / CALLS);
    say(line);
}

int main(void) {
    @autoreleasepool {
        say("app: main\n");
        tell_speed();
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

        // lsd asks this about every app, and SpringBoard does not find those that do not fit.
        struct { int type, subtype; } kind = { 0x0100000C, 2 }; // arm64e
        int grade = 0;
        size_t room = sizeof grade;
        if (sysctlbyname("kern.grade_cputype", &grade, &room, &kind, sizeof kind) || grade < 1) {
            say("app: nobody knows whether a program fits this device\n");
            return 40;
        }
        say("app: programs for this device fit\n");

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
        const int plain = timer_fires(false), roomy = timer_fires(true);
        if (plain || roomy) {
            say([NSString stringWithFormat:@"app: kernel timers wrong, %d and %d\n", plain, roomy].UTF8String);
            return 9;
        }
        say("app: kernel timers ok\n");
        const int wrong = time_with_count();
        if (wrong) {
            say([NSString stringWithFormat:@"app: time wrong, %d\n", wrong].UTF8String);
            return 10;
        }
        say("app: time ok\n");
        const int missing = files_and_waiting();
        if (missing) {
            say([NSString stringWithFormat:@"app: files and waiting wrong, %d (%s)\n", missing, strerror(errno)].UTF8String);
            return 11;
        }
        say("app: files and waiting ok\n");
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
