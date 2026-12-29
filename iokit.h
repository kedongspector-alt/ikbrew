// SPDX-License-Identifier: GPL-3.0-or-later
// IOKit services that Brew plays for its guests. Everything iOS lets an app use, the
// GPU above all, stays iOS's own: only what it refuses is answered here. The first
// such service is the display (iokit.cpp).
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct { // a value that an event, known by its port, reaches at some time
    uint32_t port;
    uint64_t value;
} ik_swap_event;

typedef struct {
    uint32_t number, surface; // an IOSurface's id, or 0
    int wait_count, signal_count;
    ik_swap_event waits[5];   // the picture is in the surface once these have come
    ik_swap_event signals[5]; // to be told once the picture is off the screen again
} ik_swap;

typedef struct {
    uint32_t width, height, ppi;
    void (*show)(uint32_t surface); // an IOSurface's id: it is on the screen from now on
    void (*swap)(const ik_swap *swap); // the same for a swap with its events; may be NULL
} ik_panel;

#ifdef __OBJC__
#import <IOSurface/IOSurfaceRef.h>
// Waits for a swap's picture, has `put` show it on the main thread, and tells whoever waits for
// the picture before that it is off the screen. Returns at once. In glass.m.
void ik_glass_swap(const ik_swap *swap, void (*put)(IOSurfaceRef picture));
#endif

// The guest's display. Without one there is no such service, and guests see iOS's own.
void ik_set_panel(const ik_panel *panel);

// How often `show` was called for this panel.
int ik_panel_frames(void);

// Puts a surface on the display without a swap. Returns the frames so far, or -1 without a display.
int ik_panel_show(uint32_t surface);

typedef struct { // a message a guest sends, and where it waits for the answer
    uint64_t from, into;
    uint32_t size, room; // of the message, and for the answer
    uint32_t to, reply, id;
} ik_iokit_request;

// Answers a request to IOKit if it is about a service of ours. `result` is what the
// message call then returns. False: it is for iOS.
bool ik_iokit_message(const ik_iokit_request *message, uint64_t *result);

// iOS did not open the service `to` for an app. For the few that iOS's own programs cannot
// do without, the answer at `into` becomes a connection of ours that agrees to everything.
bool ik_iokit_refused(const ik_iokit_request *message);

// News of the phone's power, for the guests that signed up for it. They sign up with Brew:
// iOS waits up to 30 seconds for the consent of each that signs up with it, and the consent
// goes to the stand-in. Returns how many were told.
#define IK_POWER_OFF        0xe0000250u // kIOMessageSystemWillPowerOff
#define IK_POWER_SLEEP      0xe0000280u // kIOMessageSystemWillSleep
#define IK_POWER_WAKING     0xe0000320u // kIOMessageSystemWillPowerOn
#define IK_POWER_AWAKE      0xe0000300u // kIOMessageSystemHasPoweredOn
int ik_power_news(uint32_t message);

// The same for iokit_user_client_trap, a call without a message.
bool ik_iokit_trap(uint32_t connection, uint64_t *result);

// Whether this thread has given the display a picture.
bool ik_draws_here(void);

// What kind of thing a port of IOKit's is, "ours" for one of Brew's.
void ik_iokit_class(uint32_t port, char *name, size_t room);

// Guest memory, from dyld_run.c.
bool ik_copy_in(void *to, uint64_t from, size_t size);
bool ik_copy_out(uint64_t to, const void *from, size_t size);

#ifdef __cplusplus
}
#endif
