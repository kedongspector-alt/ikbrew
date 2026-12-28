// SPDX-License-Identifier: GPL-3.0-or-later
// The guest's screen: a framebuffer it draws into and three calls of our own.
// This is ikbrew's channel, not an iOS interface.
#pragma once
#include <stdint.h>

#define IK_SCREEN_W 390
#define IK_SCREEN_H 640

#define IK_CALL_SCREEN  4096 // (int32 size[2]) -> framebuffer address, RGBA bytes
#define IK_CALL_PRESENT 4097 // () shows the framebuffer, paced to about 60 Hz
#define IK_CALL_INPUT   4098 // (int32 point[2]) -> IK_INPUT_*

#define IK_INPUT_NONE 0
#define IK_INPUT_TAP  1
#define IK_INPUT_QUIT 2

typedef struct {
    void (*present)(const uint32_t *pixels, int width, int height);
    int (*input)(int32_t point[2]); // top left origin
} ik_display;

// Set by the host before running a program that draws.
void ik_set_display(const ik_display *display);
