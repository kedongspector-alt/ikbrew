// SPDX-License-Identifier: GPL-3.0-or-later
// Guest programs in more than one of Brew's processes. launchd stays in Brew; a
// service it starts can run in a helper. The two sides are joined by the shared
// state (shared.h) and by what the app fills in here (helper_link.m).
#pragma once
#include <mach/mach.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/stat.h>

typedef struct { // a service to run, as launchd and iOS's own description want it
    int pid, number, argc;
    uint32_t uid, persona, persona_type;
    char label[128], exec_path[256], args[8][128], env[2][160];
    char program[1024];          // its file
    mach_port_t bootstrap;       // where it finds launchd
    uint64_t bootstrap_identity; // that port in the shared state
} ik_service;

// What can be done to a file by its name.
enum { IK_STAT, IK_ACCESS, IK_MKDIR, IK_RMDIR, IK_UNLINK, IK_RENAME, IK_LINK, IK_CLONE, IK_SYMLINK, IK_READLINK };
typedef struct {
    struct stat st;
    int length; // of the text a link holds
    char text[1024];
} ik_file_answer;

typedef struct {
    // In Brew: hands a service over. Must not wait for the helper.
    bool (*start)(const ik_service *service);
    // In a helper: a file of the guest's own data, which only Brew can open.
    // A descriptor, or an error number below zero.
    int (*open_file)(const char *path, int flags, int mode);
    // The same for the rest. `other` is the second name, or what a new link is to say;
    // `how` is the mode or the flags. 0, or an error number below zero.
    int (*on_file)(int what, const char *path, const char *other, uint32_t how, ik_file_answer *answer);
    // In a helper: a program has ended.
    void (*ended)(int pid, int code);
} ik_remote;
void ik_set_remote(const ik_remote *remote);

// Brew's side.
void *ik_shared(size_t *size);
int ik_open_shared_file(const char *path, int flags, int mode);
int ik_on_shared_file(int what, const char *path, const char *other, uint32_t how, ik_file_answer *answer);
void ik_remote_ended(int pid, int code);
int ik_open_trace(void); // trace.txt once more, for a helper to add to

// The helper's side.
void ik_join(void *shared);
bool ik_run_remote(const ik_service *service);
void ik_set_trace_fd(int fd);
