// Brew's helper: an app extension, so a process of its own with addresses of its
// own. For now it only reports what iOS gives it: JIT, addresses, memory, and
// whether it can reach Brew's folder and Brew itself. See helper_host.m.
#import <Foundation/Foundation.h>
#include "helper.h"
#include "ikernel.h"

#include <mach/mach.h>
#import <objc/runtime.h>
#include <os/proc.h>
#include <string.h>
#include <unistd.h>

extern const uint8_t hello_blob[], hello_blob_end[];
extern int csops(pid_t pid, unsigned int ops, void *useraddr, size_t usersize);

// iOS takes only a few kinds of objects out of a request; anything else ends the
// helper. Brew sends one more on purpose: the endpoint it can be called on.
static BOOL (*g_validate)(id, SEL, Class, NSString *, BOOL);
static BOOL validate(id self, SEL name, Class kind, NSString *key, BOOL invocations) {
    if (kind == NSXPCListenerEndpoint.class) return YES;
    return g_validate(self, name, kind, key, invocations);
}

__attribute__((constructor)) static void allow_endpoints(void) {
    Method check = class_getInstanceMethod(NSClassFromString(@"NSXPCDecoder"),
                                           NSSelectorFromString(@"_validateAllowedClass:forKey:allowingInvocations:"));
    if (check) g_validate = (BOOL (*)(id, SEL, Class, NSString *, BOOL))method_setImplementation(check, (IMP)validate);
}

@interface BrewHelper : NSObject <NSExtensionRequestHandling>
@end

@implementation BrewHelper {
    NSMutableString *_report;
    NSString *_file; // in Brew's folder, nil if that is out of reach
}

- (void)say:(NSString *)format, ... NS_FORMAT_FUNCTION(1, 2) {
    va_list list;
    va_start(list, format);
    NSString *line = [[[NSString alloc] initWithFormat:format arguments:list] stringByAppendingString:@"\n"];
    va_end(list);
    [_report appendString:line];
    FILE *out = _file ? fopen(_file.fileSystemRepresentation, "a") : NULL;
    if (!out) return;
    fputs(line.UTF8String, out);
    fclose(out);
}

- (void)beginRequestWithExtensionContext:(NSExtensionContext *)context {
    NSExtensionItem *item = context.inputItems.firstObject;
    NSDictionary *info = item.userInfo ?: @{};
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        @autoreleasepool {
            self->_report = [NSMutableString new];
            [self examine:info];
            NSExtensionItem *answer = [NSExtensionItem new];
            answer.userInfo = @{ HELPER_REPORT: [self->_report copy] };
            [context completeRequestReturningItems:@[answer] completionHandler:nil];
        }
    });
}

- (void)examine:(NSDictionary *)info {
    // Brew hands over a bookmark of its folder; without it a helper sees only its own.
    int number = [info[HELPER_NUMBER] intValue];
    NSError *problem = nil;
    BOOL stale = NO;
    NSURL *place = info[HELPER_FOLDER] ? [NSURL URLByResolvingBookmarkData:info[HELPER_FOLDER] options:0 relativeToURL:nil
                                                       bookmarkDataIsStale:&stale error:&problem] : nil;
    BOOL opened = [place startAccessingSecurityScopedResource];
    NSString *folder = place.path;
    NSString *file = [folder stringByAppendingPathComponent:[NSString stringWithFormat:@"helper-%d.txt", number]];
    if (file && [NSData.data writeToFile:file atomically:NO]) _file = file;

    [self say:@"helper %d: started as process %d", number, getpid()];
    [self say:@"  can write in Brew's folder: %@", _file ? @"yes"
        : [NSString stringWithFormat:@"no (folder %@, opened %d, %@)", folder ?: @"unknown", opened, problem ?: @"no error"]];
    NSArray *names = folder ? [NSFileManager.defaultManager contentsOfDirectoryAtPath:folder error:nil] : nil;
    int readable = 0;
    for (NSString *name in @[@"launchd", @"notifyd", @"cfprefsd", @"configd", @"runningboardd", @"lsd", @"containermanagerd", @"usermanagerd", @"containermanagerd_system"])
        if ([names containsObject:name] && access([folder stringByAppendingPathComponent:name].fileSystemRepresentation, R_OK) == 0) readable++;
    [self say:@"  Apple programs it can read there: %d", readable];

    // What it was signed with, out of its own signature.
    static char blob[1 << 16];
    bool signedWith = csops(getpid(), 7 /* CS_OPS_ENTITLEMENTS_BLOB */, blob, sizeof blob - 1) == 0;
    const char *text = blob + 8;
    [self say:@"  signed with: get-task-allow %@, more memory %@, large addresses %@",
        !signedWith ? @"?" : strstr(text, "get-task-allow") ? @"yes" : @"no",
        !signedWith ? @"?" : strstr(text, "increased-memory-limit") ? @"yes" : @"no",
        !signedWith ? @"?" : strstr(text, "extended-virtual-addressing") ? @"yes" : @"no"];

    [self say:@"  address space: %@, room for %d programs", ik_large_addresses() ? @"large" : @"small", ik_rooms()];
    task_vm_info_data_t memory = { 0 };
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&memory, &count);
    [self say:@"  memory: uses %llu MB, may use %zu MB more", memory.phys_footprint >> 20, os_proc_available_memory() >> 20];

    NSXPCListenerEndpoint *back = info[HELPER_ENDPOINT];
    if (back) {
        NSXPCConnection *line = [[NSXPCConnection alloc] initWithListenerEndpoint:back];
        line.remoteObjectInterface = [NSXPCInterface interfaceWithProtocol:@protocol(BrewLink)];
        [line resume];
        dispatch_semaphore_t answered = dispatch_semaphore_create(0);
        __block NSString *said = nil;
        id<BrewLink> brew = [line remoteObjectProxyWithErrorHandler:^(NSError *problem) {
            said = problem.localizedDescription;
            dispatch_semaphore_signal(answered);
        }];
        [brew hello:getpid() reply:^(NSString *words) {
            said = words;
            dispatch_semaphore_signal(answered);
        }];
        bool late = dispatch_semaphore_wait(answered, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) != 0;
        [self say:@"  a call to Brew: %@", late ? @"no answer" : said];
        [line invalidate];
    }

    [self say:@"  JIT at the start: %@", ik_jit_ready() ? @"ready" : @"off"];
    if ([info[HELPER_WAITS] boolValue]) {
        // Half seconds in which it really runs: it may be paused with Brew.
        int waited = 0;
        while (!ik_jit_ready() && waited < 400) { usleep(500000); waited++; }
        [self say:@"  JIT after %d s: %@", waited / 2, ik_jit_ready() ? @"READY" : @"still off"];
        if (ik_jit_ready()) {
            sleep(2); // let StikDebug let go
            [self runProgram];
        }
    } else sleep(20); // stay, so all helpers are there at once
    [self say:@"helper %d: done", number];
}

// The decisive one: a small program under iOS's own dyld, inside this process.
- (void)runProgram {
    NSString *home = NSTemporaryDirectory(), *program = [home stringByAppendingPathComponent:@"hello.macho"];
    NSString *trace = [home stringByAppendingPathComponent:@"run.txt"];
    [[NSData dataWithBytes:hello_blob length:(NSUInteger)(hello_blob_end - hello_blob)] writeToFile:program atomically:YES];
    ik_set_trace_path(trace.fileSystemRepresentation);
    [self say:@"  running a program inside the helper..."];
    static char log[1 << 20];
    bool passed = ik_run_dyld("/usr/lib/dyld", program.fileSystemRepresentation, log, sizeof log);
    NSString *said = [NSString stringWithUTF8String:log] ?: @"";
    for (NSString *line in [said componentsSeparatedByString:@"\n"])
        if ([line containsString:@"output["] || [line containsString:@"FAULT"] || [line containsString:@"ended with"] ||
            [line containsString:@"blocked"] || [line hasPrefix:@"cache:"]) [self say:@"    %@", line];
    [self say:@"  program inside the helper: %@", passed ? @"PASS" : @"FAIL"];
}
@end
