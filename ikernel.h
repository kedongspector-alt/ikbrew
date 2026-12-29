// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <stdbool.h>
#include <stddef.h>

#ifndef IK_BUILD
#define IK_BUILD "of unknown origin" // the build scripts say which commit it is
#endif

// True once a debugger has attached (CS_DEBUGGED), which is what JIT needs here.
bool ik_jit_ready(void);

// Whether the app may use addresses far past 16 GB. Without that, only one guest
// program fits at a time.
bool ik_large_addresses(void);

// How many programs would find room: each needs one unbroken stretch the size of
// a shared cache copy (4882 MB on 23C55).
int ik_rooms(void);

// Every log line is also appended to this file, so it survives a crash.
void ik_set_trace_path(const char *path);

// While muted, ik_log does nothing: a program drawing frames would fill the disk.
void ik_mute_log(bool muted);
bool ik_log_muted(void);

// The same for the calling thread only. Returns what it was before.
bool ik_hush(bool hushed);

// Appends to the current run's log.
void ik_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

// Starts a fresh log for a run.
void ik_begin_log(char *log, size_t log_size);

// Reports whether a second shared cache could fit in this process.
bool ik_probe(char *log, size_t log_size);

// Loads a dyld and a dynamic executable, runs dyld and logs what it asks for.
bool ik_run_dyld(const char *dyld_path, const char *main_path, char *log, size_t log_size);

// Runs one of iOS's own services and reports after `seconds`. `client_path` may
// be NULL, or a program to run once the service has checked in; the result is
// then whether that program exited 0.
bool ik_run_service(const char *dyld_path, const char *main_path, const char *exec_path,
                    const char *client_path, int seconds, char *log, size_t log_size);

// Whether launchd's next run may start the real SpringBoard, if it is in Brew's folder.
void ik_want_shell(bool wanted);

// Loads the Mach-O at `path`, runs it and writes a trace into `log`.
// Returns true if it exited 0.
bool ik_run_guest(const char *path, char *log, size_t log_size);
