// SPDX-License-Identifier: GPL-3.0-or-later
// Milestone 19: use iOS's settings service. Run once to store a setting and,
// as another program, once more to read it back ("read" as its argument).
#include <CoreFoundation/CoreFoundation.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static void say(const char *text) { write(1, text, strlen(text)); }

int main(int argc, char **argv) {
    CFStringRef app = CFSTR("cafe.prism.settings"), key = CFSTR("order"), value = CFSTR("one flat white");
    if (argc < 2 || strcmp(argv[1], "read") != 0) {
        say("settings: storing\n");
        CFPreferencesSetAppValue(key, value, app);
        if (!CFPreferencesAppSynchronize(app)) { say("settings: could not be stored\n"); return 1; }
        say("settings: stored\n");
        return 0;
    }
    say("settings: reading\n");
    CFPropertyListRef found = CFPreferencesCopyAppValue(key, app);
    if (!found) { say("settings: nothing there\n"); return 2; }
    char text[64] = "?";
    if (CFGetTypeID(found) == CFStringGetTypeID()) CFStringGetCString(found, text, sizeof text, kCFStringEncodingUTF8);
    char line[96];
    snprintf(line, sizeof line, "settings: found \"%s\"\n", text);
    say(line);
    return CFEqual(found, value) ? 0 : 3;
}
