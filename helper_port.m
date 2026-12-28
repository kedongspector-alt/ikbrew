// SPDX-License-Identifier: GPL-3.0-or-later
// Mach messages between Brew and its helpers, the way Apple's services talk.
#import "helper.h"
#include <dlfcn.h>
#include <string.h>

void brew_put_port(xpc_object_t message, mach_port_t port) {
    void (*put)(xpc_object_t, const char *, mach_port_t) =
        (void (*)(xpc_object_t, const char *, mach_port_t))dlsym(RTLD_DEFAULT, "xpc_dictionary_set_mach_send");
    if (put) put(message, "port", port);
}

mach_port_t brew_take_port(xpc_object_t message) {
    mach_port_t (*take)(xpc_object_t, const char *) =
        (mach_port_t (*)(xpc_object_t, const char *))dlsym(RTLD_DEFAULT, "xpc_dictionary_copy_mach_send");
    return take ? take(message, "port") : MACH_PORT_NULL;
}

kern_return_t brew_send(mach_port_t to, mach_port_t back, uint32_t word) {
    brew_note note = { 0 };
    note.head.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0) | MACH_MSGH_BITS_COMPLEX;
    note.head.msgh_size = sizeof note;
    note.head.msgh_remote_port = to;
    note.head.msgh_id = 4242;
    note.body.msgh_descriptor_count = 1;
    note.back.name = back;
    note.back.disposition = back ? MACH_MSG_TYPE_MAKE_SEND : MACH_MSG_TYPE_COPY_SEND;
    note.back.type = MACH_MSG_PORT_DESCRIPTOR;
    note.word = word;
    return mach_msg(&note.head, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof note, 0, MACH_PORT_NULL, 2000, MACH_PORT_NULL);
}

kern_return_t brew_receive(mach_port_t at, brew_note_received *into, int *pid) {
    memset(into, 0, sizeof *into);
    kern_return_t result = mach_msg(&into->note.head,
        MACH_RCV_MSG | MACH_RCV_TIMEOUT | MACH_RCV_TRAILER_TYPE(MACH_MSG_TRAILER_FORMAT_0) |
        MACH_RCV_TRAILER_ELEMENTS(MACH_RCV_TRAILER_AUDIT), 0, sizeof *into, at, 5000, MACH_PORT_NULL);
    if (result == KERN_SUCCESS && pid) *pid = (int)into->trailer.msgh_audit.val[5];
    return result;
}
