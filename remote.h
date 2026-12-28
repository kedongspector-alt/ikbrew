// SPDX-License-Identifier: GPL-3.0-or-later
// Guest programs in more than one of Brew's processes. launchd stays in Brew; a
// service it starts can run in a helper. The two sides are joined by the shared
// state (shared.h) and by what the app fills in here (helper_link.m).
#pragma once
#include <mach/mach.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct { // a service to run, as launchd and iOS's own description want it
    int pid, number, argc;
    uint32_t uid, persona, persona_type;
    char label[128], exec_path[256], args[8][128], env[2][160];
    char program[1024];          // its file
    mach_port_t bootstrap;       // where it finds launchd
    uint64_t bootstrap_identity; // that port in the shared state
} ik_service;

typedef struct {
    // In Brew: hands a service over. Must not wait for the helper.
    bool (*start)(const ik_service *service);
    // In a helper: a file of the guest's own data, which only Brew can open.
    // A descriptor, or an error number below zero.
    int (*open_file)(const char *path, int flags, int mode);
    // In a helper: a program has ended.
    void (*ended)(int pid, int code);
} ik_remote;
void ik_set_remote(const ik_remote *remote);

// Brew's side.
void *ik_shared(size_t *size);
int ik_open_shared_file(const char *path, int flags, int mode);
void ik_remote_ended(int pid, int code);
int ik_open_trace(void); // trace.txt once more, for a helper to add to

// The helper's side.
void ik_join(void *shared);
bool ik_run_remote(const ik_service *service);
void ik_set_trace_fd(int fd);
