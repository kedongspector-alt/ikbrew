#pragma once
#include <stdbool.h>
#include <stddef.h>

// True once a debugger has attached (CS_DEBUGGED), which is what JIT needs here.
bool ik_jit_ready(void);

// Every log line is also appended to this file, so it survives a crash.
void ik_set_trace_path(const char *path);

// Runs the built-in guest and writes a trace into `log`. Returns true if it exited 0.
bool ik_run_guest(char *log, size_t log_size);
