// SPDX-License-Identifier: GPL-3.0-or-later
// Do the two ways in which Brew ends a wait for an answer that cannot come do so? A thread
// waits as libdispatch does, on its own reply port. See hang_up() in dyld_run.c.
#include <mach/mach.h>
#include <mach/notify.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>

extern mach_port_t thread_get_special_reply_port(void);

typedef struct { mach_port_t service, answers; int result; } wait;

static void *waits(void *context) {
    wait *w = context;
    struct { mach_msg_header_t head; uint8_t room[256]; } message = { 0 };
    w->answers = thread_get_special_reply_port();
    if (w->service) { // a question that nobody reads
        message.head.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE);
        message.head.msgh_remote_port = w->service;
        message.head.msgh_local_port = w->answers;
        message.head.msgh_id = 5;
        kern_return_t sent = mach_msg(&message.head, MACH_SEND_MSG, sizeof message.head, 0, MACH_PORT_NULL, 0, MACH_PORT_NULL);
        if (sent) { w->result = (int)sent; return NULL; }
    }
    kern_return_t kr = mach_msg(&message.head, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof message, w->answers, 5000, MACH_PORT_NULL);
    w->result = kr ? (int)kr : message.head.msgh_id;
    return NULL;
}

int main(void) {
    int failures = 0;
    for (int asked = 0; asked < 2; asked++) {
        wait w = { 0 };
        pthread_t thread;
        kern_return_t kr = KERN_SUCCESS;
        if (asked) {
            mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &w.service);
            mach_port_insert_right(mach_task_self(), w.service, w.service, MACH_MSG_TYPE_MAKE_SEND);
        }
        pthread_create(&thread, NULL, waits, &w);
        usleep(200000);
        if (asked) { // thrown away unread
            struct { mach_msg_header_t head; uint8_t room[256]; } message;
            kr = mach_msg(&message.head, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof message, w.service, 0, MACH_PORT_NULL);
            if (!kr) mach_msg_destroy(&message.head);
        } else { // never sent: a right to answer is given back unused
            mach_port_t right = MACH_PORT_NULL;
            mach_msg_type_name_t kind = 0;
            kr = mach_port_extract_right(mach_task_self(), w.answers, MACH_MSG_TYPE_MAKE_SEND_ONCE, &right, &kind);
            if (!kr) mach_port_deallocate(mach_task_self(), right);
        }
        pthread_join(thread, NULL);
        const int ok = !kr && w.result == MACH_NOTIFY_SEND_ONCE;
        failures += !ok;
        printf("wake: %s: %s (0x%x, 0x%x)\n", asked ? "question thrown away" : "question never sent", ok ? "ok" : "FAILED", kr, w.result);
    }
    return failures;
}
