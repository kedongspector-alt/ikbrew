// SPDX-License-Identifier: GPL-3.0-or-later
// Milestones 11 and 12: launch a second program, talk to it over pipes, then
// serve a Mach message sent to a name it looks up.
#include <spawn.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include "service.h"

static int shared_name = 1; // each process must have its own

static void say(const char *text) { write(1, text, strlen(text)); }

int main(void) {
    mach_port_t service = MACH_PORT_NULL;
    if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &service) != KERN_SUCCESS ||
        mach_port_insert_right(mach_task_self(), service, service, MACH_MSG_TYPE_MAKE_SEND) != KERN_SUCCESS ||
        ik_guest_call(IK_CALL_REGISTER, (long)"cafe.prism.echo", service) != 0) {
        say("parent: could not offer the service\n");
        return 6;
    }

    int to_child[2], from_child[2];
    if (pipe(to_child) || pipe(from_child)) { say("parent: no pipes\n"); return 1; }
    char in[16], out[16];
    snprintf(in, sizeof in, "%d", to_child[0]);
    snprintf(out, sizeof out, "%d", from_child[1]);
    char *const argv[] = { "child", in, out, NULL };
    char *const envp[] = { NULL };
    pid_t pid = 0;
    say("parent: launching a child\n");
    int error = posix_spawn(&pid, "/programs/child", NULL, NULL, argv, envp);
    if (error) { say("parent: spawn failed\n"); return 2; }

    static const char ping[] = "ping from the parent";
    write(to_child[1], ping, sizeof ping);
    char reply[64] = { 0 };
    if (read(from_child[0], reply, sizeof reply - 1) <= 0) { say("parent: no reply\n"); return 3; }
    say("parent: got \"");
    say(reply);
    say("\"\n");

    ik_message message = { 0 };
    if (mach_msg(&message.head, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof message, service, 5000,
                 MACH_PORT_NULL) != KERN_SUCCESS) {
        say("parent: no request arrived\n");
        return 7;
    }
    message.text[sizeof message.text - 1] = 0;
    say("parent: service was asked \"");
    say(message.text);
    say("\"\n");
    message.head.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0);
    message.head.msgh_local_port = MACH_PORT_NULL;
    message.head.msgh_size = IK_SEND_SIZE;
    strlcpy(message.text, "one flat white, coming up", sizeof message.text);
    if (mach_msg(&message.head, MACH_SEND_MSG, IK_SEND_SIZE, 0, MACH_PORT_NULL, 0, MACH_PORT_NULL) !=
        KERN_SUCCESS) {
        say("parent: could not reply\n");
        return 8;
    }

    int status = 0;
    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        say("parent: child did not finish cleanly\n");
        return 4;
    }
    if (shared_name != 1) { say("parent: the child changed my variable\n"); return 5; }
    say("parent: two processes work\n");
    return 0;
}
