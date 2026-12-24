#pragma once
#include <stdbool.h>
#include <stddef.h>

// True once a debugger has attached (CS_DEBUGGED), which is what JIT needs here.
bool ik_jit_ready(void);

// Runs the built-in guest and writes a trace into `log`. Returns true if it exited 0.
bool ik_run_guest(char *log, size_t log_size);
