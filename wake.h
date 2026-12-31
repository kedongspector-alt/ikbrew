// SPDX-License-Identifier: GPL-3.0-or-later
// Ends a thread's wait for an answer that nobody is going to send. `answers` is the port the
// thread waits on, which libdispatch gives to one thread alone (its special reply port).
//
// A question that names that port for its answer is sent to a port of our own, and thrown away
// with it. The kernel then tells whoever waits that the right to answer is gone (a message with
// the id MACH_NOTIFY_SEND_ONCE), just as it does when a service quits. Such a right cannot be had
// in any other way: mach_port_extract_right refuses with KERN_INVALID_CAPABILITY.
#pragma once
#include <mach/mach.h>

static inline kern_return_t ik_end_wait(mach_port_t answers) {
    mach_port_t nowhere = MACH_PORT_NULL;
    kern_return_t kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &nowhere);
    if (kr != KERN_SUCCESS) return kr;
    mach_msg_header_t question = {
        .msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE),
        .msgh_size = sizeof question,
        .msgh_remote_port = nowhere,
        .msgh_local_port = answers,
    };
    kr = mach_msg(&question, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof question, 0, MACH_PORT_NULL, 0, MACH_PORT_NULL);
    mach_port_mod_refs(mach_task_self(), nowhere, MACH_PORT_RIGHT_RECEIVE, -1);
    return kr;
}
