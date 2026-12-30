// SPDX-License-Identifier: GPL-3.0-or-later
// The mini kernel: runs a loaded guest and answers its system calls.
#include "ikernel.h"
#include "loader.h"
#include "remote.h"
#include "kernel_internal.h"
#include "names.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <pthread.h>
#include <stdatomic.h>
#include <setjmp.h>
#include <stdlib.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <sys/ucontext.h>
#include <unistd.h>

extern int csops(pid_t pid, unsigned int ops, void *useraddr, size_t usersize);
#define CS_OPS_STATUS 0
extern const void *_dyld_get_shared_cache_range(size_t *length);
#define CS_DEBUGGED   0x10000000u

extern _Noreturn void ik_enter(const void *entry, void *sp, const uint64_t regs[6]);

#define STACK_SIZE (1u << 20)

_Thread_local uint64_t ik_guest_tsd;
static pthread_key_t g_tsd_key;
static int g_tsd_slot = -1;

static void find_tsd_slot(void) {
    static const uint64_t mark = 0x1D5E7A11C0FFEE5ull;
    uint64_t base = 0;
    if (getenv("IK_TRAPS") || pthread_key_create(&g_tsd_key, NULL) != 0) return; // for comparing on a Mac
    __asm__("mrs %0, TPIDRRO_EL0" : "=r"(base));
    // Where Apple's pthread_getspecific looks. Tried out, not taken for granted.
    if (g_tsd_key < 768 && !(base & 7) && pthread_setspecific(g_tsd_key, (const void *)mark) == 0 &&
        ((const volatile uint64_t *)base)[g_tsd_key] == mark)
        g_tsd_slot = (int)g_tsd_key;
    pthread_setspecific(g_tsd_key, NULL);
}

int ik_tsd_slot(void) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, find_tsd_slot);
    return g_tsd_slot;
}

void ik_set_guest_tsd(uint64_t value) {
    ik_guest_tsd = value;
    if (ik_tsd_slot() >= 0) pthread_setspecific(g_tsd_key, (const void *)value);
}

void ik_write_tsd_jump(uint32_t *to, uint32_t reg, int64_t back) {
    to[0] = 0xD53BD060u | reg;                                              // mrs x, TPIDRRO_EL0
    to[1] = 0xF9400000u | (uint32_t)ik_tsd_slot() << 10 | reg << 5 | reg;   // ldr x, [x, #slot * 8]
    to[2] = 0x14000000u | ((uint32_t)((back - 8) >> 2) & 0x03FFFFFFu);      // b
}
bool (*ik_fault_hook)(int sig, void *address, void *context);
static void (*g_handler)(ik_frame *);
static struct { const char *name; const uint8_t *base; size_t size; } g_images[96];
static int g_image_count;

void ik_clear_images(void) { g_image_count = 0; }

void ik_note_image(const char *name, const uint8_t *base, size_t size) {
    if (g_image_count == 96) return;
    g_images[g_image_count].name = name;
    g_images[g_image_count].base = base;
    g_images[g_image_count].size = size;
    g_image_count++;
}

// Single guest, single thread for this milestone.
static char *g_log;
static size_t g_log_size, g_log_used;
static ik_image g_image; // static: must survive longjmp
static uint8_t *g_stack;
static _Thread_local jmp_buf g_exit;
static _Thread_local int g_exit_code;
static pthread_mutex_t g_log_lock = PTHREAD_RECURSIVE_MUTEX_INITIALIZER;
static int g_trace_fd = -1;
static uint64_t g_trace_used; // bytes written by this process
static char g_trace_path[1024];
static _Thread_local sigjmp_buf g_fault;
static _Thread_local volatile sig_atomic_t g_in_guest;

void ik_set_trace_path(const char *path) {
    snprintf(g_trace_path, sizeof g_trace_path, "%s", path);
}

static volatile bool g_muted;
void ik_mute_log(bool muted) { g_muted = muted; }
bool ik_log_muted(void) { return g_muted; }

static _Thread_local volatile bool g_hushed;
bool ik_hush(bool hushed) { bool was = g_hushed; g_hushed = hushed; return was; }

void ik_log(const char *fmt, ...) {
    char line[1024];
    if (g_muted || g_hushed) return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    size_t len = (size_t)n < sizeof line ? (size_t)n : sizeof line - 1;
    pthread_mutex_lock(&g_log_lock);
    // The phone has little room, and programs go on after a run has ended.
    static const uint64_t most = 400ull << 20;
    if (g_trace_fd >= 0 && g_trace_used < most) {
        write(g_trace_fd, line, len);
        g_trace_used += len;
        if (g_trace_used >= most) write(g_trace_fd, "\n#### the log is full, nothing more is written\n", 47);
    }
    // When full, drop the middle: the start and the end say the most.
    if (g_log_used + len >= g_log_size && g_log_size >= 65536 && len < g_log_size / 4) {
        static const char gap[] = "\n... part of the log left out ...\n";
        size_t keep = g_log_size / 4, tail = g_log_size / 4;
        memcpy(g_log + keep, gap, sizeof gap - 1);
        memmove(g_log + keep + sizeof gap - 1, g_log + g_log_used - tail, tail);
        g_log_used = keep + sizeof gap - 1 + tail;
        g_log[g_log_used] = 0;
    }
    if (g_log_used + len < g_log_size) {
        memcpy(g_log + g_log_used, line, len);
        g_log_used += len;
        g_log[g_log_used] = 0;
    }
    pthread_mutex_unlock(&g_log_lock);
}

bool ik_in_dyld(uint64_t address) {
    for (int i = 0; i < g_image_count; i++) {
        uint64_t base = (uint64_t)g_images[i].base;
        if (address < base || address - base >= g_images[i].size) continue;
        if (strcmp(g_images[i].name, "dyld") == 0) return true;
        if (strcmp(g_images[i].name, "cache") != 0) return false;
        Dl_info info;
        size_t host_size = 0;
        const uint8_t *host = _dyld_get_shared_cache_range(&host_size);
        return host && address - base < host_size && dladdr(host + (address - base), &info) &&
               info.dli_fname && strcmp(info.dli_fname, "/usr/lib/dyld") == 0;
    }
    return false;
}

// "name+0xoffset" for an address inside a loaded image.
static void log_address(const char *label, uint64_t address) {
    for (int i = 0; i < g_image_count; i++) {
        uint64_t base = (uint64_t)g_images[i].base;
        if (address >= base && address - base < g_images[i].size) {
            uint64_t offset = address - base;
            // The guest cache is a copy of this system's, so the app's own copy
            // can name the function at the same offset.
            Dl_info info;
            size_t host_size = 0;
            const uint8_t *host = _dyld_get_shared_cache_range(&host_size);
            if (strcmp(g_images[i].name, "cache") == 0 && host && offset < host_size &&
                dladdr(host + offset, &info) && info.dli_sname) {
                const char *file = strrchr(info.dli_fname, '/'), *name = info.dli_sname;
                char method[240];
                if (strcmp(name, "<redacted>") == 0 && ik_method_name((uint64_t)info.dli_saddr, info.dli_fbase, method, sizeof method))
                    name = method;
                ik_log("%s %s+0x%llx %s %s\n", label, g_images[i].name, (unsigned long long)offset,
                       file ? file + 1 : info.dli_fname, name);
            } else {
                ik_log("%s %s+0x%llx\n", label, g_images[i].name, (unsigned long long)offset);
            }
            return;
        }
    }
    ik_log("%s 0x%llx\n", label, (unsigned long long)address);
}

// Follows the frame pointer chain, reading through the VM layer so that a
// broken chain ends the walk instead of faulting again.
static void log_backtrace(uint64_t fp) {
    for (int i = 0; i < 24 && fp; i++) {
        uint64_t frame[2];
        vm_size_t got = 0;
        if (vm_read_overwrite(mach_task_self(), (vm_address_t)fp, sizeof frame, (vm_address_t)frame, &got)
                != KERN_SUCCESS || got != sizeof frame || !frame[1])
            break;
        log_address("  from", frame[1] & 0x0000007fffffffffull);
        fp = frame[0];
    }
}

void ik_log_stack(uint64_t address, uint64_t fp) {
    log_address("  at", address & 0x0000007fffffffffull);
    log_backtrace(fp);
}

bool ik_in_guest_image(uint64_t address) {
    for (int i = 0; i < g_image_count; i++)
        if (address >= (uint64_t)g_images[i].base && address - (uint64_t)g_images[i].base < g_images[i].size) return true;
    return false;
}

static void log_note(const char *library, const char *text) { ik_log("  %s says: %s\n", library, text); }

// The instructions around `pc`, to be read elsewhere: what a check that failed looked at.
static void log_code(uint64_t pc) {
    uint32_t words[8];
    for (uint64_t at = (pc & ~31ull) - 800; at < pc + 64; at += sizeof words) {
        vm_size_t got = 0;
        if (vm_read_overwrite(mach_task_self(), (vm_address_t)at, sizeof words, (vm_address_t)words, &got) != KERN_SUCCESS) continue;
        ik_log("  code 0x%llx: %08x %08x %08x %08x %08x %08x %08x %08x\n", (unsigned long long)at, words[0], words[1], words[2],
               words[3], words[4], words[5], words[6], words[7]);
    }
}

// A faulting guest is reported and abandoned instead of taking the app down.
static void on_fault(int sig, siginfo_t *info, void *context) {
    if (ik_may_fault) siglongjmp(ik_way_out, 1);
    if (g_in_guest && ik_fault_hook && ik_fault_hook(sig, info->si_addr, context)) return;
    ucontext_t *uc = context;
    uint64_t pc = uc->uc_mcontext->__ss.__pc;
    uint64_t lr = uc->uc_mcontext->__ss.__lr;
    g_muted = g_hushed = false;
    ik_log("FAULT sig %d addr %p pc 0x%llx lr 0x%llx\n", sig, info->si_addr,
           (unsigned long long)pc, (unsigned long long)lr);
    log_address("pc is", pc);
    log_address("lr is", lr);
    log_backtrace(uc->uc_mcontext->__ss.__fp);
    for (int i = 0; i < 28; i += 4)
        ik_log("  x%d: 0x%llx 0x%llx 0x%llx 0x%llx\n", i, (unsigned long long)uc->uc_mcontext->__ss.__x[i],
               (unsigned long long)uc->uc_mcontext->__ss.__x[i + 1], (unsigned long long)uc->uc_mcontext->__ss.__x[i + 2],
               (unsigned long long)uc->uc_mcontext->__ss.__x[i + 3]);
    if (ik_in_guest_image(pc)) {
        log_code(pc);
        for (int i = 0; i < g_image_count; i++) {
            const uint64_t base = (uint64_t)g_images[i].base;
            if (strcmp(g_images[i].name, "cache") == 0 && pc >= base && pc - base < g_images[i].size) ik_crash_notes(base, log_note);
        }
    }
    if (g_in_guest) siglongjmp(g_fault, 1);
    signal(sig, SIG_DFL);
}

static _Atomic bool g_handles_faults;

bool ik_try_copy(void *to, const void *from, size_t size) {
    if (!g_handles_faults || ik_may_fault) { // somebody else waits for this thread's next fault
        vm_size_t got = 0;
        return vm_read_overwrite(mach_task_self(), (vm_address_t)from, size, (vm_address_t)to, &got) == KERN_SUCCESS && got == size;
    }
    bool ok = false;
    if (sigsetjmp(ik_way_out, 0) == 0) {
        ik_may_fault = 1;
        atomic_signal_fence(memory_order_seq_cst); // the copy stays between these two
        memcpy(to, from, size);
        atomic_signal_fence(memory_order_seq_cst);
        ok = true;
    }
    ik_may_fault = 0;
    return ok;
}

static void install_fault_handler(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_fault;
    // NODEFER: a trap handler may itself touch an unfilled page, and the guest
    // may leave it by longjmp.
    sa.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigemptyset(&sa.sa_mask);
    const int sigs[] = { SIGSEGV, SIGBUS, SIGILL, SIGTRAP };
    for (size_t i = 0; i < sizeof sigs / sizeof sigs[0]; i++) sigaction(sigs[i], &sa, NULL);
    g_handles_faults = true;
}

// Asked once: later on, something may be in that place.
static bool g_large_addresses;
static void try_large_addresses(void) {
    size_t page = (size_t)getpagesize();
    vm_address_t at = 0xF00000000ull;
    if (vm_allocate(mach_task_self(), &at, page, VM_FLAGS_FIXED) != KERN_SUCCESS) return;
    vm_deallocate(mach_task_self(), at, page);
    g_large_addresses = true;
}

bool ik_large_addresses(void) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, try_large_addresses);
    return g_large_addresses;
}

int ik_rooms(void) {
    const vm_address_t low = 0x300000000ull, end = ik_large_addresses() ? 0xFC0000000ull : 0x458000000ull;
    const vm_size_t span = 4882ull << 20;
    int rooms = 0;
    for (vm_address_t at = low; at < end;) {
        vm_address_t used = at;
        vm_size_t size = 0;
        natural_t depth = 0;
        vm_region_submap_info_data_64_t info;
        mach_msg_type_number_t count = VM_REGION_SUBMAP_INFO_COUNT_64;
        if (vm_region_recurse_64(mach_task_self(), &used, &size, &depth, (vm_region_recurse_info_t)&info, &count) != KERN_SUCCESS)
            used = end; // nothing above
        if (used > end) used = end;
        if (used > at) rooms += (int)((used - at) / span);
        if (used >= end || used + size <= at) break;
        at = used + size;
    }
    return rooms;
}

static bool debugger_attached(void) {
    int mib[] = { CTL_KERN, KERN_PROC, KERN_PROC_PID, getpid() };
    struct kinfo_proc info;
    size_t size = sizeof info;
    memset(&info, 0, sizeof info);
    return sysctl(mib, 4, &info, &size, NULL, 0) == 0 && (info.kp_proc.p_flag & P_TRACED);
}

bool ik_jit_ready(void) {
#ifdef IK_HOST_TEST
    return true; // the build machine needs no debugger to run these pages
#else
    uint32_t flags = 0;
    return csops(getpid(), CS_OPS_STATUS, &flags, sizeof flags) == 0 && (flags & CS_DEBUGGED);
#endif
}

// XNU convention: error = carry set, x0 = errno.
static void ret_ok(ik_frame *f, uint64_t value) { f->x[0] = value; f->nzcv &= ~IK_CARRY; }
static void ret_err(ik_frame *f, int err)       { f->x[0] = (uint64_t)err; f->nzcv |= IK_CARRY; }

static bool inside(uint64_t addr, uint64_t len, const uint8_t *start, size_t size) {
    uint64_t base = (uint64_t)start;
    return addr >= base && len <= size && addr - base <= size - len;
}

static void sample_syscall(ik_frame *f) {
    int64_t num = (int64_t)f->x[16];
    // write is not traced, so the trace does not split the guest's own output.
    if (num != 4) ik_log("[svc %lld]\n", (long long)num);

    switch (num) {
    case 1: // exit
        g_exit_code = (int)f->x[0];
        longjmp(g_exit, 1);
    case 4: // write
        if (f->x[0] != 1 && f->x[0] != 2) { ret_err(f, EBADF); return; }
        if (!inside(f->x[1], f->x[2], g_image.rx, g_image.size) &&
            !inside(f->x[1], f->x[2], g_stack, STACK_SIZE)) { ret_err(f, EFAULT); return; }
        ik_log("%.*s", (int)f->x[2], (const char *)f->x[1]);
        ret_ok(f, f->x[2]);
        return;
    case 20: // getpid: the guest sees itself as pid 1
        ret_ok(f, 1);
        return;
    default:
        ik_log("  unimplemented\n");
        ret_err(f, ENOSYS);
        return;
    }
}

void ik_dispatch(ik_frame *f) { g_handler(f); }

_Noreturn void ik_exit_guest(int code) {
    g_exit_code = code;
    longjmp(g_exit, 1);
}

int ik_execute(void (*handler)(ik_frame *), const void *entry, void *sp, const uint64_t regs[6]) {
    g_handler = handler;
    install_fault_handler();
    g_exit_code = -1;
    if (sigsetjmp(g_fault, 1) == 0) {
        g_in_guest = 1;
        if (setjmp(g_exit) == 0) ik_enter(entry, sp, regs);
    }
    g_in_guest = 0;
    return g_exit_code;
}

// Puts argv at the top of a fresh stack and returns the 16-byte aligned sp.
static uint8_t *build_stack(long *argc, char ***argv) {
    static const char *args[] = { "guest", "brew" };
    uint8_t *top = g_stack + STACK_SIZE;
    char **list = (char **)(top - 64);
    char *strings = (char *)(top - 32);
    for (int i = 0; i < 2; i++) {
        size_t n = strlen(args[i]) + 1;
        memcpy(strings, args[i], n);
        list[i] = strings;
        strings += n;
    }
    list[2] = NULL;
    *argc = 2;
    *argv = list;
    return top - 64;
}

void ik_begin_log(char *log, size_t log_size) {
    g_log = log;
    g_log_size = log_size;
    g_log_used = 0;
    g_muted = false;
    if (log_size) log[0] = 0;

    if (g_trace_fd >= 0) close(g_trace_fd);
    g_trace_fd = g_trace_path[0] ? open(g_trace_path, O_WRONLY | O_CREAT | O_TRUNC | O_APPEND, 0644) : -1;
    g_trace_used = 0;
    ik_log("Brew build %s\n", IK_BUILD);
}

// Helpers write to the same file: with O_APPEND no line lands on another.
int ik_open_trace(void) { return g_trace_path[0] ? open(g_trace_path, O_WRONLY | O_CREAT | O_APPEND, 0644) : -1; }
void ik_set_trace_fd(int fd) { g_trace_fd = fd; }

bool ik_run_guest(const char *path, char *log, size_t log_size) {
    ik_begin_log(log, log_size);

    if (!ik_jit_ready()) {
        ik_log("blocked: no JIT. Enable it with StikDebug, then run again.\n");
        return false;
    }
    if (debugger_attached()) {
        ik_log("blocked: a debugger is still attached. Let StikDebug detach first.\n");
        return false;
    }

    if (!ik_load(path, &g_image, false)) return false;
    ik_clear_images();
    ik_note_image("guest", g_image.rx, g_image.size);

    g_stack = mmap(NULL, STACK_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (g_stack == MAP_FAILED) {
        ik_log("stack mmap failed: %s\n", strerror(errno));
        ik_unload(&g_image);
        return false;
    }
    long argc;
    char **argv;
    uint8_t *sp = build_stack(&argc, &argv);

    ik_log("entering guest...\n");
    const uint64_t regs[6] = { (uint64_t)argc, (uint64_t)argv };
    ik_execute(sample_syscall, g_image.entry, sp, regs);
    ik_log("guest exit code %d\n", g_exit_code);
    munmap(g_stack, STACK_SIZE);
    ik_unload(&g_image);
    return g_exit_code == 0;
}
