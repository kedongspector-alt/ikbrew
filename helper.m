// SPDX-License-Identifier: GPL-3.0-or-later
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
    NSXPCConnection *_line; // to Brew
    int _number;
}

- (void)say:(NSString *)format, ... NS_FORMAT_FUNCTION(1, 2) {
    va_list list;
    va_start(list, format);
    NSString *line = [[[NSString alloc] initWithFormat:format arguments:list] stringByAppendingString:@"\n"];
    va_end(list);
    [_report appendString:line];
    line = [line stringByTrimmingCharactersInSet:NSCharacterSet.newlineCharacterSet];
    [[_line remoteObjectProxyWithErrorHandler:^(NSError *problem) { (void)problem; }] say:line from:_number];
}

- (void)beginRequestWithExtensionContext:(NSExtensionContext *)context {
    NSExtensionItem *item = context.inputItems.firstObject;
    NSDictionary *info = item.userInfo ?: @{};
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        @autoreleasepool {
            if ([info[HELPER_SERVES] boolValue]) { // the request stays open, and the helper with it
                brew_serve(info[HELPER_PORTS]);
                return;
            }
            self->_report = [NSMutableString new];
            [self examine:info];
            NSExtensionItem *answer = [NSExtensionItem new];
            answer.userInfo = @{ HELPER_REPORT: [self->_report copy] };
            [context completeRequestReturningItems:@[answer] completionHandler:nil];
        }
    });
}

// Calls Brew and waits for its answer, nil if none comes.
- (id)ask:(void (^)(id<BrewLink> brew, void (^reply)(id answer)))question {
    dispatch_semaphore_t answered = dispatch_semaphore_create(0);
    __block id got = nil;
    void (^reply)(id) = ^(id answer) {
        got = answer;
        dispatch_semaphore_signal(answered);
    };
    question([_line remoteObjectProxyWithErrorHandler:^(NSError *problem) { (void)problem; reply(nil); }], reply);
    return dispatch_semaphore_wait(answered, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) ? nil : got;
}

// Hands Brew a port, gets a Mach message on it with a port of Brew's, answers there.
- (void)tryPorts:(NSXPCListenerEndpoint *)place {
    xpc_endpoint_t plain = [place respondsToSelector:@selector(_endpoint)] ? [place _endpoint] : nil;
    mach_port_t mine = MACH_PORT_NULL;
    if (!plain || mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &mine) != KERN_SUCCESS ||
        mach_port_insert_right(mach_task_self(), mine, mine, MACH_MSG_TYPE_MAKE_SEND) != KERN_SUCCESS) {
        [self say:@"  Mach ports: no way to send one"];
        return;
    }
    xpc_connection_t way = xpc_connection_create_from_endpoint(plain);
    xpc_connection_set_event_handler(way, ^(xpc_object_t event) { (void)event; });
    xpc_connection_resume(way);
    xpc_object_t message = xpc_dictionary_create(NULL, NULL, 0);
    brew_put_port(message, mine);
    xpc_connection_send_message(way, message);
    brew_note_received note;
    int from = 0;
    kern_return_t result = brew_receive(mine, &note, &from);
    if (result) [self say:@"  Mach message from Brew: none (0x%x)", result];
    else {
        kern_return_t sent = brew_send(note.note.back.name, MACH_PORT_NULL, note.note.word + 1);
        [self say:@"  Mach message from Brew: %u, from process %d; answered: %s", note.note.word, from, sent ? "FAILED" : "yes"];
    }
    xpc_connection_cancel(way);
}

- (void)examine:(NSDictionary *)info {
    _number = [info[HELPER_NUMBER] intValue];
    if (info[HELPER_ENDPOINT]) {
        _line = [[NSXPCConnection alloc] initWithListenerEndpoint:info[HELPER_ENDPOINT]];
        _line.remoteObjectInterface = [NSXPCInterface interfaceWithProtocol:@protocol(BrewLink)];
        [_line resume];
    }
    [self say:@"helper %d: started as process %d", _number, getpid()];
    NSString *words = [self ask:^(id<BrewLink> brew, void (^reply)(id)) { [brew hello:getpid() reply:reply]; }];
    [self say:@"  a call to Brew: %@", words ?: @"no answer"];

    // Files come from Brew already open.
    NSFileHandle *file = [self ask:^(id<BrewLink> brew, void (^reply)(id)) { [brew open:@"launchd" reply:reply]; }];
    uint32_t start = 0;
    ssize_t n = file ? pread(file.fileDescriptor, &start, sizeof start, 0) : -1;
    [self say:@"  Brew's launchd file, opened for it: %@", n == 4 ? (start == 0xFEEDFACF ? @"readable" : @"readable, but odd") : @"no"];
    if (info[HELPER_PORTS]) [self tryPorts:info[HELPER_PORTS]];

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
    } else sleep(60); // stay, so all helpers are there at once
    [self say:@"helper %d: done", _number];
    [self ask:^(id<BrewLink> brew, void (^reply)(id)) { [brew hello:0 reply:reply]; }]; // all said has arrived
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
