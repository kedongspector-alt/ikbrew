// SPDX-License-Identifier: GPL-3.0-or-later
// Brew's side of a helper that runs guest services: starts it, has JIT switched on
// for it, shares the bookkeeping, hands services over and opens files for it.
#import <UIKit/UIKit.h>
#include "helper.h"
#include "ikernel.h"
#include "remote.h"
#include "shared.h"

#include <fcntl.h>

@interface NSExtension : NSObject // private, looked up at run time
+ (instancetype)extensionWithIdentifier:(NSString *)identifier error:(NSError **)error;
- (void)beginExtensionRequestWithInputItems:(NSArray *)items completion:(void (^)(NSUUID *request))completion;
- (int)pidForRequestIdentifier:(NSUUID *)request;
- (void)setRequestCancellationBlock:(void (^)(NSUUID *request, NSError *error))block;
- (void)setRequestInterruptionBlock:(void (^)(NSUUID *request))block;
@end

static NSExtension *g_extension; // iOS ends a helper when nobody holds its extension
static xpc_connection_t g_listener, g_helper;
static dispatch_queue_t g_queue;
static void (^g_tell)(NSString *text, BOOL ready, BOOL failed);

static void tell(NSString *text, BOOL ready, BOOL failed) {
    dispatch_async(dispatch_get_main_queue(), ^{
        if (g_tell) g_tell(text, ready, failed);
        if (ready || failed) g_tell = nil;
    });
}

// Called by launchd's own thread with the lock held, so nothing here may wait.
static bool start_service(const ik_service *service) {
    if (!g_helper) return false;
    int file = open(service->program, O_RDONLY);
    if (file < 0) return false;
    xpc_object_t message = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_string(message, "op", "run");
    xpc_dictionary_set_data(message, "service", service, sizeof *service);
    xpc_dictionary_set_fd(message, "program", file);
    brew_put_port(message, service->bootstrap);
    xpc_connection_send_message(g_helper, message);
    close(file);
    return true;
}

static void answer(xpc_connection_t helper, xpc_object_t message) {
    const char *op = xpc_dictionary_get_string(message, "op") ?: "";
    if (strcmp(op, "join") == 0) {
        g_helper = helper;
        size_t size = 0;
        void *shared = ik_shared(&size);
        xpc_object_t reply = xpc_dictionary_create_reply(message);
        xpc_object_t memory = xpc_shmem_create(shared, size);
        int trace = ik_open_trace();
        if (memory) xpc_dictionary_set_value(reply, "shared", memory);
        if (trace >= 0) xpc_dictionary_set_fd(reply, "trace", trace);
        xpc_connection_send_message(helper, reply);
        if (trace >= 0) close(trace);
        tell(@"The helper shares Brew's bookkeeping.", NO, NO);
    } else if (strcmp(op, "jit") == 0) {
        const ik_remote remote = { .start = start_service };
        ik_set_remote(&remote);
        tell(@"The helper has JIT.", YES, NO);
    } else if (strcmp(op, "open") == 0) {
        xpc_object_t reply = xpc_dictionary_create_reply(message);
        int file = ik_open_shared_file(xpc_dictionary_get_string(message, "path") ?: "",
                                       (int)xpc_dictionary_get_int64(message, "flags"), (int)xpc_dictionary_get_int64(message, "mode"));
        if (file >= 0) {
            xpc_dictionary_set_fd(reply, "file", file);
            close(file);
        } else xpc_dictionary_set_int64(reply, "error", -file);
        xpc_connection_send_message(helper, reply);
    } else if (strcmp(op, "file") == 0) {
        xpc_object_t reply = xpc_dictionary_create_reply(message);
        static ik_file_answer found; // one request at a time
        memset(&found, 0, sizeof found);
        int result = ik_on_shared_file((int)xpc_dictionary_get_int64(message, "what"), xpc_dictionary_get_string(message, "path") ?: "",
                                       xpc_dictionary_get_string(message, "other") ?: "", (uint32_t)xpc_dictionary_get_int64(message, "how"), &found);
        xpc_dictionary_set_int64(reply, "result", result);
        if (!result) xpc_dictionary_set_data(reply, "answer", &found, sizeof found);
        xpc_connection_send_message(helper, reply);
    } else if (strcmp(op, "ended") == 0) {
        ik_remote_ended((int)xpc_dictionary_get_int64(message, "pid"), (int)xpc_dictionary_get_int64(message, "code"));
    } else if (strcmp(op, "failed") == 0) {
        tell(@(xpc_dictionary_get_string(message, "why") ?: "the helper gave no reason"), NO, YES);
    }
}

static void listen_for_helper(void) {
    g_queue = dispatch_queue_create("cafe.prism.ikbrew.helper", DISPATCH_QUEUE_SERIAL);
    g_listener = xpc_connection_create(NULL, g_queue);
    xpc_connection_set_event_handler(g_listener, ^(xpc_object_t peer) {
        if (xpc_get_type(peer) != XPC_TYPE_CONNECTION) return;
        xpc_connection_t helper = (xpc_connection_t)peer;
        xpc_connection_set_target_queue(helper, g_queue);
        xpc_connection_set_event_handler(helper, ^(xpc_object_t event) {
            if (xpc_get_type(event) == XPC_TYPE_DICTIONARY) { answer(helper, event); return; }
            if (g_helper == helper) g_helper = nil;
            ik_log("the line to the helper is gone\n");
        });
        xpc_connection_resume(helper);
    });
    xpc_connection_resume(g_listener);
}

static void ask_for_jit(int pid) {
    NSURL *link = [NSURL URLWithString:[NSString stringWithFormat:@"stikjit://enable-jit?bundle-id=%@&pid=%d",
                                        NSBundle.mainBundle.bundleIdentifier, pid]];
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        __block UIBackgroundTaskIdentifier task = [UIApplication.sharedApplication beginBackgroundTaskWithExpirationHandler:^{
            [UIApplication.sharedApplication endBackgroundTask:task];
            task = UIBackgroundTaskInvalid;
        }];
        [UIApplication.sharedApplication openURL:link options:@{} completionHandler:^(BOOL opened) {
            tell(opened ? @"StikDebug was asked for JIT for the helper. Come back to Brew when it is done."
                        : @"StikDebug did not open, so the helper gets no JIT.", NO, !opened);
        }];
    });
}

void brew_start_helper(void (^update)(NSString *text, BOOL ready, BOOL failed)) {
    if (g_extension) {
        update(g_helper ? @"The helper is there already." : @"The helper is gone: close and reopen Brew.", g_helper != nil, !g_helper);
        return;
    }
    g_tell = [update copy];
    NSString *place = [NSBundle.mainBundle.builtInPlugInsPath stringByAppendingPathComponent:@"BrewHelper.appex"];
    NSString *name = [NSBundle bundleWithPath:place].bundleIdentifier;
    NSError *problem = nil;
    g_extension = name ? [NSClassFromString(@"NSExtension") extensionWithIdentifier:name error:&problem] : nil;
    if (!g_extension) {
        tell([NSString stringWithFormat:@"No helper in the app (left out when signing?) %@", problem ?: @""], NO, YES);
        return;
    }
    listen_for_helper();
    [g_extension setRequestCancellationBlock:^(NSUUID *request, NSError *error) {
        ik_log("helper: gave up\n");
        tell([NSString stringWithFormat:@"The helper gave up: %@", error], NO, YES);
    }];
    [g_extension setRequestInterruptionBlock:^(NSUUID *request) {
        ik_log("helper: ended by iOS or crashed\n");
        tell(@"The helper was ended by iOS or crashed.", NO, YES);
    }];
    NSXPCListenerEndpoint *line = [NSXPCListenerEndpoint new];
    [line _setEndpoint:xpc_endpoint_create(g_listener)];
    NSExtensionItem *item = [NSExtensionItem new];
    item.userInfo = @{ HELPER_PORTS: line, HELPER_SERVES: @YES };
    [g_extension beginExtensionRequestWithInputItems:@[item] completion:^(NSUUID *request) {
        int pid = request ? [g_extension pidForRequestIdentifier:request] : 0;
        if (pid <= 0) { tell(@"iOS did not start the helper.", NO, YES); return; }
        tell([NSString stringWithFormat:@"The helper runs as process %d.", pid], NO, NO);
        ask_for_jit(pid);
    }];
}
