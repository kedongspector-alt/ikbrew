// SPDX-License-Identifier: GPL-3.0-or-later
// Build-machine test: the sample guest must pass, and a dynamic binary must be
// rejected rather than run.
#include "display.h"
#include "ikernel.h"
#include "iokit.h"
#include "remote.h"
#include <IOSurface/IOSurfaceRef.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int g_frames, g_lit;

static void count_frame(const uint32_t *pixels, int width, int height) {
    g_frames++;
    int lit = 0; // pixels that differ from the background in the corner
    for (int i = 0; i < width * height; i++) lit += pixels[i] != pixels[0];
    if (lit > g_lit) g_lit = lit;
}

static int scripted_input(int32_t point[2]) {
    if (g_frames == 10) { point[0] = 200; point[1] = 100; return IK_INPUT_TAP; }
    return g_frames >= 30 ? IK_INPUT_QUIT : IK_INPUT_NONE;
}

// The display of the "screen" test. Every picture must be a whole one of ours.
static ik_panel g_panel = { .width = 390, .height = 844, .ppi = 153 };
static int g_bad;

static void check_surface(uint32_t surface) {
    if (++g_frames == 5) ik_mute_log(true);
    IOSurfaceRef picture = IOSurfaceLookup(surface);
    if (!picture || IOSurfaceGetWidth(picture) != g_panel.width || IOSurfaceGetHeight(picture) != g_panel.height) {
        g_bad++;
    } else {
        IOSurfaceLock(picture, kIOSurfaceLockReadOnly, NULL);
        const uint8_t *base = IOSurfaceGetBaseAddress(picture);
        int sun = 0;
        for (size_t y = 0; y < g_panel.height; y++) {
            const uint32_t *row = (const uint32_t *)(base + y * IOSurfaceGetBytesPerRow(picture));
            for (size_t x = 0; x < g_panel.width; x++) sun += row[x] == 0xFFFFD060u;
        }
        if (*(const uint32_t *)base != 0xFF1C1740u || sun < 1000) g_bad++;
        if (sun > g_lit) g_lit = sun;
        IOSurfaceUnlock(picture, kIOSurfaceLockReadOnly, NULL);
    }
    if (picture) CFRelease(picture);
}

int main(int argc, char **argv) {
    static char log[8192];
    if (argc == 3 && strcmp(argv[1], "screen") == 0) {
        static char big[1 << 20];
        setvbuf(stdout, NULL, _IOLBF, 0);
        g_panel.show = check_surface;
        ik_set_panel(&g_panel);
        ik_set_display(&(ik_display){ count_frame, scripted_input });
        ik_set_trace_path("trace.txt");
        bool ended = ik_run_dyld("/usr/lib/dyld", argv[2], big, sizeof big);
        bool good = ended && g_frames >= 30 && !g_bad && ik_panel_frames() == g_frames;
        printf("--- screen\n%s\nscreen: %d pictures, %d bad, %d pixels of sun: %s\n", big, g_frames, g_bad, g_lit,
               good ? "PASS" : "FAILED");
        fflush(stdout);
        _exit(good ? 0 : 1);
    }
    if (argc == 3 && strcmp(argv[1], "metal") == 0) {
        static char big[1 << 20];
        setvbuf(stdout, NULL, _IOLBF, 0);
        ik_set_display(&(ik_display){ count_frame, scripted_input });
        ik_set_trace_path("trace.txt");
        bool drew = ik_run_dyld("/usr/lib/dyld", argv[2], big, sizeof big);
        printf("--- metal\n%s\nmetal frames %d, drawn pixels %d\n", big, g_frames, g_lit);
        fflush(stdout);
        _exit(drew ? 0 : 1);
    }
    if (argc >= 3 && strcmp(argv[1], "launchd") == 0) { // on its own: it cannot be torn down
        // As in a helper: every file of the guest's own by way of the calls Brew answers.
        const char *forward = getenv("IK_FORWARD");
        if (forward && strcmp(forward, "1") == 0)
            ik_set_remote(&(ik_remote){ .open_file = ik_open_shared_file, .on_file = ik_on_shared_file });
        static char big[1 << 20];
        setvbuf(stdout, NULL, _IOLBF, 0);
        ik_set_trace_path("trace.txt");
        bool runs = ik_run_service("/usr/lib/dyld", argv[2], "/sbin/launchd", argc > 3 ? argv[3] : NULL,
                                   argc > 3 ? 20 : 10, big, sizeof big);
        printf("--- launchd\n%s", big);
        fflush(stdout);
        _exit(runs ? 0 : 1);
    }
    setvbuf(stdout, NULL, _IOLBF, 0); // the guest may take us down
    if (argc == 6) {
        static char big[1 << 20];
        ik_set_trace_path("trace.txt"); // survives the guest killing us
        bool hello = ik_run_dyld("/usr/lib/dyld", argv[2], big, sizeof big);
        ik_set_trace_path("");
        printf("--- dyld\n%s", big);
        ik_set_trace_path("trace.txt");
        bool app = ik_run_dyld("/usr/lib/dyld", argv[3], big, sizeof big);
        ik_set_trace_path("");
        printf("--- app\n%s", big);
        ik_set_display(&(ik_display){ count_frame, scripted_input });
        ik_set_trace_path("trace.txt");
        ik_run_dyld("/usr/lib/dyld", argv[4], big, sizeof big);
        ik_set_trace_path("");
        printf("--- gfx\n%s\ngfx frames %d, drawn pixels %d\n", big, g_frames, g_lit);
        ik_set_trace_path("trace.txt");
        bool two = ik_run_dyld("/usr/lib/dyld", argv[5], big, sizeof big);
        ik_set_trace_path("");
        printf("--- two\n%s", big);
        // This Mac's own notifyd, as a stand-in for the phone's, and a program
        // that gets a notification through it.
        ik_set_trace_path("trace.txt");
        bool notified = ik_run_service("/usr/lib/dyld", "mac/notifyd", "/usr/sbin/notifyd", "mac/notify.macho", 20,
                       big, sizeof big);
        ik_set_trace_path("");
        printf("--- service\n%s", big);
        printf("tests: hello %s, app %s, two %s, service %s\n", hello ? "ok" : "FAILED", app ? "ok" : "FAILED",
               two ? "ok" : "FAILED", notified ? "ok" : "FAILED");
        fflush(stdout);
        _exit(hello && app && two && notified ? 0 : 1); // its threads are still running
    }
    if (argc < 2) return 2;
    bool probed = ik_probe(log, sizeof log);
    printf("--- probe\n%s", log);
    printf("rooms: %d, addresses %s\n", ik_rooms(), ik_large_addresses() ? "large" : "small");
    if (!probed) puts("probe: fewer than two copies on this machine");
    bool ok = ik_run_guest(argv[1], log, sizeof log);
    printf("--- %s\n%s", argv[1], log);
    if (!ok) return 1;
    bool dynamic_ran = ik_run_guest(argv[0], log, sizeof log);
    printf("--- %s\n%s", argv[0], log);
    return dynamic_ran ? 1 : 0;
}
