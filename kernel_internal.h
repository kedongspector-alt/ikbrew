// SPDX-License-Identifier: GPL-3.0-or-later
// Shared between the trap core (ikernel.c) and the dyld personality (dyld_run.c).
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define IK_CARRY (1ull << 29)

// Must match the frame layout in trampoline.S.
typedef struct {
    uint64_t x[18];
    uint64_t lr;
    uint64_t nzcv;
} ik_frame;

// The guest's thread pointer. `mrs x, TPIDRRO_EL0` in loaded code is patched to
// read this, because that register belongs to the host's own thread.
extern _Thread_local uint64_t ik_guest_tsd;
void ik_set_guest_tsd(uint64_t value); // always through this: patched code reads a second copy

// That copy is in one of the host thread's own slots, so three instructions find it and
// change nothing but the register asked for. Its number, or -1: then a trap has to do.
int ik_tsd_slot(void);
#define IK_TSD_JUMP 12 // bytes
void ik_write_tsd_jump(uint32_t *to, uint32_t reg, int64_t back); // `back`: bytes from `to` to where it goes on

// memcpy, but false if there is no such memory. Asking the kernel to copy is a message to
// it and back, 2 us each time, and every call of a guest hands over something.
bool ik_try_copy(void *to, const void *from, size_t size);

// Given first refusal of every fault. `context` is the ucontext_t. Returns true
// if it dealt with it and the guest should resume.
extern bool (*ik_fault_hook)(int sig, void *address, void *context);

// Images named in fault reports.
void ik_clear_images(void);
void ik_note_image(const char *name, const uint8_t *base, size_t size);

// Logs where a guest thread is: an address in it, and who called, from its frame pointer.
void ik_log_stack(uint64_t address, uint64_t fp);
bool ik_in_guest_image(uint64_t address);

// True if `address` is code of dyld: the loaded one, or the one in a guest cache.
bool ik_in_dyld(uint64_t address);

// Runs guest code on `sp` until it exits or faults. Returns the exit code, or -1.
// May be called on several host threads at once; exit and fault state are per thread.
int ik_execute(void (*handler)(ik_frame *), const void *entry, void *sp, const uint64_t regs[6]);
_Noreturn void ik_exit_guest(int code);
