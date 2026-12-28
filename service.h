// SPDX-License-Identifier: GPL-3.0-or-later
// ikbrew's stand-in for launchd's name lookup. These are our own calls, not the
// bootstrap_* interface Apple's programs use. All guest processes live in one
// host process, so a Mach port name means the same thing in each of them.
#pragma once
#include <mach/mach.h>

extern mach_port_t mach_reply_port(void); // not declared by every SDK

#define IK_CALL_REGISTER 4099 // (name, port) -> 0 on success
#define IK_CALL_LOOKUP   4100 // (name) -> port, or 0

typedef struct {
    mach_msg_header_t head;
    char text[64];
    mach_msg_max_trailer_t trailer; // room for what the kernel appends
} ik_message;

#define IK_SEND_SIZE (sizeof(mach_msg_header_t) + 64)

static inline long ik_guest_call(long number, long first, long second) {
    register long x16 __asm__("x16") = number;
    register long x0 __asm__("x0") = first;
    register long x1 __asm__("x1") = second;
    __asm__ volatile("svc #0x80" : "+r"(x0), "+r"(x1) : "r"(x16) : "memory", "cc");
    return x0;
}
