// SPDX-License-Identifier: GPL-3.0-or-later
// What Brew and its helpers say to each other.
#pragma once
#import <Foundation/Foundation.h>
#include <mach/mach.h>
#include <xpc/xpc.h>

// Keys of the request that starts a helper, and of its answer.
#define HELPER_NUMBER   @"number"
#define HELPER_WAITS    @"waits"    // whether it should wait for JIT and use it
#define HELPER_ENDPOINT @"endpoint" // where Brew takes calls
#define HELPER_PORTS    @"ports"    // where Brew takes Mach ports
#define HELPER_REPORT   @"report"
#define HELPER_SERVES   @"serves"   // not a test: it is to run guest services
#define HELPER_COUNT    3

@protocol BrewLink
- (void)say:(NSString *)line from:(int)number;
- (void)hello:(int)pid reply:(void (^)(NSString *words))reply;
// A file of Brew's folder, already open: a helper may not open it itself.
- (void)open:(NSString *)name reply:(void (^)(NSFileHandle *file))reply;
@end

// Private parts of XPC. An NSXPCListenerEndpoint is a wrapper around a plain one,
// and Mach ports travel in plain XPC messages only.
@interface NSXPCListenerEndpoint (Brew)
- (void)_setEndpoint:(xpc_endpoint_t)endpoint;
- (xpc_endpoint_t)_endpoint;
@end
void brew_put_port(xpc_object_t message, mach_port_t port);
mach_port_t brew_take_port(xpc_object_t message);

// The Mach message both sides try the line with.
typedef struct {
    mach_msg_header_t head;
    mach_msg_body_t body;
    mach_msg_port_descriptor_t back; // where to answer, or nothing
    uint32_t word;
} brew_note;
typedef struct { brew_note note; mach_msg_audit_trailer_t trailer; } brew_note_received;
kern_return_t brew_send(mach_port_t to, mach_port_t back, uint32_t word);
// Waits up to 5 seconds. `pid` is who iOS says it came from.
kern_return_t brew_receive(mach_port_t at, brew_note_received *into, int *pid);

// Starts the helper that runs guest services. `update` is called on the main
// thread until it is ready, or has failed.
void brew_start_helper(void (^update)(NSString *text, BOOL ready, BOOL failed));
// In the helper: joins Brew. Returns once it has JIT; the services run on.
void brew_serve(NSXPCListenerEndpoint *line);

// Starts three helpers and collects what they report. `update` gets the text so
// far, on the main thread; `finished` is true the last time.
void brew_test_helpers(NSString *folder, void (^update)(NSString *text, BOOL finished));
