// SPDX-License-Identifier: GPL-3.0-or-later
// Names of Objective-C methods in iOS's libraries, for the log.
#pragma once
#include <setjmp.h>
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// `function` is where a function starts and `image` the header of its library, both in this
// app's own copy of the shared cache (dladdr tells both). Writes "-[Class method]", or
// "after -[Class method]" for a block or a plain function that comes behind one.
bool ik_method_name(uint64_t function, const void *image, char *to, size_t room);

// What the libraries of a guest wrote down before they crashed on purpose ("the reason of an
// assertion"). `base` is where that guest's copy of the shared cache is. Calls `tell` for each.
void ik_crash_notes(uint64_t base, void (*tell)(const char *library, const char *text));

// While ik_may_fault is set, a fault of this thread is to jump here instead.
extern _Thread_local sigjmp_buf ik_way_out;
extern _Thread_local volatile sig_atomic_t ik_may_fault;
