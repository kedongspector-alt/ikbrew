// SPDX-License-Identifier: GPL-3.0-or-later
// The helper's side: joins Brew's bookkeeping, waits for JIT, then runs the guest
// services Brew hands over. Files of the guest's own data are opened by Brew.
#import <Foundation/Foundation.h>
#include "helper.h"
#include "ikernel.h"
#include "remote.h"
#include "shared.h"

#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

static xpc_connection_t g_brew;

// On a thread of its own: asking replaces the calling thread's private reply port,
// which the guest's libraries on it have already noted down.
static xpc_object_t ask(xpc_object_t question) {
    __block xpc_object_t got = nil;
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        got = xpc_connection_send_message_with_reply_sync(g_brew, question);
        dispatch_semaphore_signal(done);
    });
    dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
    return got && xpc_get_type(got) == XPC_TYPE_DICTIONARY ? got : nil;
}

static xpc_object_t question(const char *op) {
    xpc_object_t message = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_string(message, "op", op);
    return message;
}

static int open_file(const char *path, int flags, int mode) {
    xpc_object_t message = question("open");
    xpc_dictionary_set_string(message, "path", path);
    xpc_dictionary_set_int64(message, "flags", flags);
    xpc_dictionary_set_int64(message, "mode", mode);
    xpc_object_t reply = ask(message);
    if (!reply) return -EIO;
    int file = xpc_dictionary_dup_fd(reply, "file");
    if (file >= 0) return file;
    int error = (int)xpc_dictionary_get_int64(reply, "error");
    return -(error ? error : EIO);
}

static int on_file(int what, const char *path, const char *other, uint32_t how, ik_file_answer *answer) {
    xpc_object_t message = question("file");
    xpc_dictionary_set_int64(message, "what", what);
    xpc_dictionary_set_string(message, "path", path);
    xpc_dictionary_set_string(message, "other", other ?: "");
    xpc_dictionary_set_int64(message, "how", how);
    xpc_object_t reply = ask(message);
    if (!reply) return -EIO;
    size_t size = 0;
    const void *data = xpc_dictionary_get_data(reply, "answer", &size);
    if (data && size == sizeof *answer) memcpy(answer, data, sizeof *answer);
    return (int)xpc_dictionary_get_int64(reply, "result");
}

static void ended(int pid, int code) {
    xpc_object_t message = question("ended");
    xpc_dictionary_set_int64(message, "pid", pid);
    xpc_dictionary_set_int64(message, "code", code);
    xpc_connection_send_message(g_brew, message);
}

static void failed(const char *why) {
    xpc_object_t message = question("failed");
    xpc_dictionary_set_string(message, "why", why);
    xpc_connection_send_message(g_brew, message);
}

// The program's file comes open from Brew; the loader wants one of our own.
static bool keep_program(int from, ik_service *service) {
    const char *name = strrchr(service->exec_path, '/');
    NSString *path = [NSTemporaryDirectory() stringByAppendingPathComponent:@(name ? name + 1 : "program")];
    int to = open(path.fileSystemRepresentation, O_WRONLY | O_CREAT | O_TRUNC, 0700);
    static char part[1 << 16];
    ssize_t n = -1;
    off_t at = 0;
    while (from >= 0 && to >= 0 && (n = pread(from, part, sizeof part, at)) > 0) {
        if (write(to, part, (size_t)n) != n) { n = -1; break; }
        at += n;
    }
    if (from >= 0) close(from);
    if (to >= 0) close(to);
    strlcpy(service->program, path.fileSystemRepresentation, sizeof service->program);
    return n == 0 && at > 0;
}

static void run(xpc_object_t message) {
    size_t size = 0;
    const void *data = xpc_dictionary_get_data(message, "service", &size);
    static ik_service service;
    if (!data || size != sizeof service) return;
    memcpy(&service, data, sizeof service);
    service.bootstrap = brew_take_port(message); // the same port under its name here
    if (!keep_program(xpc_dictionary_dup_fd(message, "program"), &service)) {
        ik_log("helper: could not take over %s: %s\n", service.exec_path, strerror(errno));
        ended(service.pid, 1);
    } else if (!service.bootstrap || !ik_run_remote(&service)) {
        ik_log("helper: could not run %s (port 0x%x)\n", service.exec_path, service.bootstrap);
        ended(service.pid, 1);
    }
}

void brew_serve(NSXPCListenerEndpoint *line) {
    dispatch_queue_t queue = dispatch_queue_create("cafe.prism.ikbrew.serve", DISPATCH_QUEUE_SERIAL);
    g_brew = xpc_connection_create_from_endpoint([line _endpoint]);
    xpc_connection_set_target_queue(g_brew, queue);
    xpc_connection_set_event_handler(g_brew, ^(xpc_object_t event) {
        if (xpc_get_type(event) != XPC_TYPE_DICTIONARY) return;
        const char *op = xpc_dictionary_get_string(event, "op");
        if (op && strcmp(op, "run") == 0) run(event);
    });
    xpc_connection_resume(g_brew);
    xpc_object_t joined = ask(question("join"));
    xpc_object_t memory = joined ? xpc_dictionary_get_value(joined, "shared") : nil;
    void *shared = NULL;
    if (!memory || xpc_shmem_map(memory, &shared) < sizeof(sh_state) || !shared) {
        failed("The helper could not map Brew's bookkeeping.");
        return;
    }
    static char log[1 << 16]; // its log goes to Brew's trace.txt
    ik_begin_log(log, sizeof log);
    ik_set_trace_fd(xpc_dictionary_dup_fd(joined, "trace"));
    ik_join(shared);
    const ik_remote remote = { .open_file = open_file, .on_file = on_file, .ended = ended };
    ik_set_remote(&remote);
    // Half seconds in which it really runs: it may be paused with Brew.
    for (int i = 0; i < 400 && !ik_jit_ready(); i++) usleep(500000);
    if (!ik_jit_ready()) { failed("The helper got no JIT."); return; }
    sleep(2); // let StikDebug let go
    xpc_connection_send_message(g_brew, question("jit"));
}
