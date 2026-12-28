// SPDX-License-Identifier: GPL-3.0-or-later
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "service.h"

static int shared_name = 1;

static void say(const char *text) { write(1, text, strlen(text)); }

// Memory reserved without access and opened later, as Apple's guard malloc does it.
static int opens_reserved_memory(void) {
    vm_address_t at = 0;
    const vm_size_t size = 3 * vm_page_size;
    if (vm_map(mach_task_self(), &at, size, 0, VM_FLAGS_ANYWHERE, MEMORY_OBJECT_NULL, 0, FALSE, VM_PROT_NONE,
               VM_PROT_DEFAULT, VM_INHERIT_DEFAULT) != KERN_SUCCESS) return 0;
    if (vm_protect(mach_task_self(), at + vm_page_size, vm_page_size, FALSE, VM_PROT_READ | VM_PROT_WRITE) != KERN_SUCCESS)
        return 0;
    volatile char *last = (volatile char *)(at + 2 * vm_page_size - 1);
    *last = 7;
    return *last == 7;
}

int main(int argc, char **argv) {
    if (argc != 3) { say("child: no arguments\n"); return 1; }
    shared_name = 2;
    if (!opens_reserved_memory()) { say("child: reserved memory stays closed\n"); return 6; }
    say("child: reserved memory opened\n");
    int in = atoi(argv[1]), out = atoi(argv[2]);
    char message[64] = { 0 };
    if (read(in, message, sizeof message - 1) <= 0) { say("child: nothing to read\n"); return 2; }
    say("child: got \"");
    say(message);
    say("\"\n");
    static const char pong[] = "pong from the child";
    write(out, pong, sizeof pong);

    mach_port_t service = (mach_port_t)ik_guest_call(IK_CALL_LOOKUP, (long)"cafe.prism.echo", 0);
    if (!service) { say("child: service not found\n"); return 4; }
    ik_message request = { 0 };
    mach_port_t answer = mach_reply_port();
    request.head.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE);
    request.head.msgh_remote_port = service;
    request.head.msgh_local_port = answer;
    request.head.msgh_size = IK_SEND_SIZE;
    request.head.msgh_id = 1;
    strlcpy(request.text, "one flat white please", sizeof request.text);
    if (mach_msg(&request.head, MACH_SEND_MSG | MACH_RCV_MSG | MACH_RCV_TIMEOUT, IK_SEND_SIZE,
                 sizeof request, answer, 5000, MACH_PORT_NULL) != KERN_SUCCESS) {
        say("child: no answer\n");
        return 5;
    }
    request.text[sizeof request.text - 1] = 0;
    say("child: the service answered \"");
    say(request.text);
    say("\"\n");
    return shared_name == 2 ? 0 : 3;
}
