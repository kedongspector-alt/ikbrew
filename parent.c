// Milestone 11: one guest program launches a second and they talk over pipes.
#include <spawn.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static int shared_name = 1; // each process must have its own

static void say(const char *text) { write(1, text, strlen(text)); }

int main(void) {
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

    int status = 0;
    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        say("parent: child did not finish cleanly\n");
        return 4;
    }
    if (shared_name != 1) { say("parent: the child changed my variable\n"); return 5; }
    say("parent: two processes work\n");
    return 0;
}
