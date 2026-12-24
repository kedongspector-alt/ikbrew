#pragma once
#include <stdbool.h>
#include <stddef.h>

// True once a debugger has attached (CS_DEBUGGED), which is what JIT needs here.
bool ik_jit_ready(void);

// Every log line is also appended to this file, so it survives a crash.
void ik_set_trace_path(const char *path);

// Appends to the current run's log.
void ik_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

// Loads the Mach-O at `path`, runs it and writes a trace into `log`.
// Returns true if it exited 0.
bool ik_run_guest(const char *path, char *log, size_t log_size);
