// Milestone 15: use one of iOS's own services. Finds notifyd by name, keeps a
// value in it, then posts a notification and waits for it to come back.
#include <dispatch/dispatch.h>
#include <mach/mach.h>
#include <notify.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static void say(const char *text) { write(1, text, strlen(text)); }

static int check(const char *step, uint32_t status) {
    char line[96];
    snprintf(line, sizeof line, "client: %s: %s (%u)\n", step, status ? "failed" : "ok", status);
    say(line);
    return status != NOTIFY_STATUS_OK;
}

extern kern_return_t bootstrap_look_up(mach_port_t, const char *, mach_port_t *); // DUMP
extern kern_return_t bootstrap_look_up2(mach_port_t, const char *, mach_port_t *, pid_t, uint64_t); // DUMP
extern mach_port_t bootstrap_port; // DUMP
int main(void) {
    mach_port_t p1 = 0, p2 = 0; // DUMP
    int k1 = bootstrap_look_up(bootstrap_port, "com.apple.system.notification_center", &p1); // DUMP
    int k2 = bootstrap_look_up2(bootstrap_port, "com.apple.system.notification_center", &p2, 0, 8); // DUMP
    char dump[99]; snprintf(dump, sizeof dump, "client: direct %d 0x%x, privileged %d 0x%x\n", k1, p1, k2, p2); say(dump); // DUMP
    int state_token = 0, token = 0;
    uint64_t state = 0;
    if (check("register", notify_register_check("cafe.prism.brew.state", &state_token))) return 1;
    if (check("set state", notify_set_state(state_token, 1926))) return 2;
    if (check("get state", notify_get_state(state_token, &state))) return 3;
    if (state != 1926) { say("client: notifyd returned another value\n"); return 4; }

    dispatch_semaphore_t arrived = dispatch_semaphore_create(0);
    if (check("listen", notify_register_dispatch("cafe.prism.brew", &token,
                                                 dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^(int t) {
            say("client: notification arrived\n");
            dispatch_semaphore_signal(arrived);
        })))
        return 5;
    if (check("post", notify_post("cafe.prism.brew"))) return 6;
    if (dispatch_semaphore_wait(arrived, dispatch_time(DISPATCH_TIME_NOW, 5 * (int64_t)NSEC_PER_SEC))) {
        say("client: no notification within 5 s\n");
        return 7;
    }
    say("client: notifyd works\n");
    return 0;
}
