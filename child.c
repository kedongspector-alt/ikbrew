#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int shared_name = 1;

static void say(const char *text) { write(1, text, strlen(text)); }

int main(int argc, char **argv) {
    if (argc != 3) { say("child: no arguments\n"); return 1; }
    shared_name = 2;
    int in = atoi(argv[1]), out = atoi(argv[2]);
    char message[64] = { 0 };
    if (read(in, message, sizeof message - 1) <= 0) { say("child: nothing to read\n"); return 2; }
    say("child: got \"");
    say(message);
    say("\"\n");
    static const char pong[] = "pong from the child";
    write(out, pong, sizeof pong);
    return shared_name == 2 ? 0 : 3;
}
