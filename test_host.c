// Build-machine test: the sample guest must pass, and a dynamic binary must be
// rejected rather than run.
#include "ikernel.h"
#include <stdio.h>

int main(int argc, char **argv) {
    static char log[8192];
    // Informational: this Mac's dyld is not the phone's, so only print it.
    if (argc == 4) {
        static char big[1 << 20];
        ik_set_trace_path("trace.txt"); // survives the guest killing us
        ik_run_dyld("/usr/lib/dyld", argv[2], big, sizeof big);
        ik_set_trace_path("");
        printf("--- dyld\n%s", big);
        ik_set_trace_path("trace.txt");
        ik_run_dyld("/usr/lib/dyld", argv[3], big, sizeof big);
        ik_set_trace_path("");
        printf("--- app\n%s", big);
    }
    if (argc < 2) return 2;
    bool probed = ik_probe(log, sizeof log);
    printf("--- probe\n%s", log);
    if (!probed) return 1;
    bool ok = ik_run_guest(argv[1], log, sizeof log);
    printf("--- %s\n%s", argv[1], log);
    if (!ok) return 1;
    bool dynamic_ran = ik_run_guest(argv[0], log, sizeof log);
    printf("--- %s\n%s", argv[0], log);
    return dynamic_ran ? 1 : 0;
}
