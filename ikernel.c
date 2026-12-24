// Milestone 1: trap a guest's `svc #0x80` without seccomp by patching each one
// into a branch to a stub that calls our own dispatcher.
#include "ikernel.h"

#include <errno.h>
#include <fcntl.h>
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <setjmp.h>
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
#define CS_DEBUGGED   0x10000000u

extern const uint8_t guest_start[], guest_code_end[], guest_end[];
extern void ik_trampoline(void);
// StikDebug universal script protocol (see trampoline.S).
extern void *jit26_prepare(void *addr, size_t len);
extern void jit26_detach(void);

#define SVC_80    0xD4001001u
#define STUB_SIZE 40
#define CARRY     (1ull << 29)

// Must match the frame layout in trampoline.S.
typedef struct {
    uint64_t x[18];
    uint64_t lr;
    uint64_t nzcv;
} ik_frame;

// Single guest, single thread for this milestone.
static char *g_log;
static size_t g_log_size, g_log_used;
static const uint8_t *g_image;
static size_t g_image_size;
static jmp_buf g_exit;
static int g_exit_code;
static int g_trace_fd = -1;
static char g_trace_path[1024];
static const uint8_t *g_mem;
static size_t g_mem_size;
static sigjmp_buf g_probe;
static volatile sig_atomic_t g_probing;

void ik_set_trace_path(const char *path) {
    snprintf(g_trace_path, sizeof g_trace_path, "%s", path);
}

static void logf_(const char *fmt, ...) {
    if (g_log_used >= g_log_size) return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(g_log + g_log_used, g_log_size - g_log_used, fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    size_t wrote = (size_t)n < g_log_size - g_log_used ? (size_t)n : g_log_size - g_log_used - 1;
    if (g_trace_fd >= 0) {
        write(g_trace_fd, g_log + g_log_used, wrote);
        fsync(g_trace_fd);
    }
    g_log_used += (size_t)n;
}

// Logs where we faulted. While probing, jumps back so the next method can be
// tried; otherwise restores the default action and lets the crash happen.
static void on_fault(int sig, siginfo_t *info, void *context) {
    ucontext_t *uc = context;
    uint64_t pc = uc->uc_mcontext->__ss.__pc;
    uint64_t base = (uint64_t)g_mem;
    logf_("FAULT sig %d addr %p pc 0x%llx\n", sig, info->si_addr, (unsigned long long)pc);
    if (pc >= base && pc - base < g_mem_size)
        logf_("pc is mapping+0x%llx\n", (unsigned long long)(pc - base));
    if (g_probing) siglongjmp(g_probe, 1);
    signal(sig, SIG_DFL);
}

static void install_fault_handler(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_fault;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    const int sigs[] = { SIGSEGV, SIGBUS, SIGILL, SIGTRAP };
    for (size_t i = 0; i < sizeof sigs / sizeof sigs[0]; i++) sigaction(sigs[i], &sa, NULL);
}

static bool debugger_attached(void) {
    int mib[] = { CTL_KERN, KERN_PROC, KERN_PROC_PID, getpid() };
    struct kinfo_proc info;
    size_t size = sizeof info;
    memset(&info, 0, sizeof info);
    return sysctl(mib, 4, &info, &size, NULL, 0) == 0 && (info.kp_proc.p_flag & P_TRACED);
}

static void log_protection(const void *addr) {
    vm_address_t at = (vm_address_t)addr;
    vm_size_t size = 0;
    vm_region_basic_info_data_64_t info;
    mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t object = MACH_PORT_NULL;
    if (vm_region_64(mach_task_self(), &at, &size, VM_REGION_BASIC_INFO_64,
                     (vm_region_info_t)&info, &count, &object) == KERN_SUCCESS)
        logf_("protection %d, max %d (r=1 w=2 x=4)\n", info.protection, info.max_protection);
}

// Three ways to get runnable memory. `rx` is where code runs, `rw` is where it
// is written (the same address for METHOD_FLIP).
typedef enum { METHOD_FLIP, METHOD_DUAL, METHOD_SCRIPT } method_t;
typedef struct { uint8_t *rx, *rw; size_t size; } region_t;

static void region_free(region_t *r) {
    if (r->rw && r->rw != r->rx) munmap(r->rw, r->size);
    if (r->rx) munmap(r->rx, r->size);
    r->rx = r->rw = NULL;
}

static bool region_alloc(method_t method, size_t size, region_t *r) {
    r->size = size;
    r->rw = NULL;
    int prot = method == METHOD_FLIP ? PROT_READ | PROT_WRITE : PROT_READ | PROT_EXEC;
    void *rx = mmap(NULL, size, prot, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (rx == MAP_FAILED) { r->rx = NULL; logf_("mmap failed: %s\n", strerror(errno)); return false; }
    r->rx = rx;
    if (method == METHOD_FLIP) { r->rw = rx; return true; }

    if (method == METHOD_SCRIPT) {
        logf_("asking StikDebug to prepare the region...\n");
        jit26_prepare(rx, size);
        logf_("prepared\n");
    }
    vm_address_t alias = 0;
    vm_prot_t cur = 0, max = 0;
    kern_return_t kr = vm_remap(mach_task_self(), &alias, size, 0, VM_FLAGS_ANYWHERE,
                                mach_task_self(), (vm_address_t)rx, FALSE,
                                &cur, &max, VM_INHERIT_NONE);
    if (kr != KERN_SUCCESS) { logf_("vm_remap failed: %d\n", kr); return false; }
    r->rw = (uint8_t *)alias;
    if (mprotect(r->rw, size, PROT_READ | PROT_WRITE) != 0) {
        logf_("alias mprotect RW failed: %s\n", strerror(errno));
        return false;
    }
    if (method == METHOD_SCRIPT) jit26_detach();
    return true;
}

static bool region_seal(method_t method, region_t *r) {
    if (method == METHOD_FLIP && mprotect(r->rx, r->size, PROT_READ | PROT_EXEC) != 0) {
        logf_("mprotect RX failed: %s\n", strerror(errno));
        return false;
    }
    sys_icache_invalidate(r->rx, r->size);
    return true;
}

bool ik_jit_ready(void) {
    uint32_t flags = 0;
    return csops(getpid(), CS_OPS_STATUS, &flags, sizeof flags) == 0 && (flags & CS_DEBUGGED);
}

// XNU convention: error = carry set, x0 = errno.
static void ret_ok(ik_frame *f, uint64_t value) { f->x[0] = value; f->nzcv &= ~CARRY; }
static void ret_err(ik_frame *f, int err)       { f->x[0] = (uint64_t)err; f->nzcv |= CARRY; }

static bool in_guest(uint64_t addr, uint64_t len) {
    uint64_t base = (uint64_t)g_image;
    return addr >= base && len <= g_image_size && addr - base <= g_image_size - len;
}

void ik_dispatch(ik_frame *f) {
    int64_t num = (int64_t)f->x[16];
    logf_("[svc %lld]\n", (long long)num);

    switch (num) {
    case 1: // exit
        g_exit_code = (int)f->x[0];
        longjmp(g_exit, 1);
    case 4: // write
        if (f->x[0] != 1 && f->x[0] != 2) { ret_err(f, EBADF); return; }
        if (!in_guest(f->x[1], f->x[2]))  { ret_err(f, EFAULT); return; }
        logf_("%.*s", (int)f->x[2], (const char *)f->x[1]);
        ret_ok(f, f->x[2]);
        return;
    case 20: // getpid: the guest sees itself as pid 1
        ret_ok(f, 1);
        return;
    default:
        logf_("  unimplemented\n");
        ret_err(f, ENOSYS);
        return;
    }
}

static uint32_t enc_b(const uint8_t *from, const uint8_t *to) {
    return 0x14000000u | ((uint32_t)((to - from) >> 2) & 0x03FFFFFFu);
}

static void write_stub(uint8_t *stub, const uint8_t *resume) {
    uint32_t code[8] = {
        0xD10203FFu,               // sub sp, sp, #128   (keep the guest's red zone)
        0xA9BF7BF0u,               // stp x16, x30, [sp, #-16]!
        0x580000DEu,               // ldr x30, =trampoline (literal at +32)
        0xD63F03C0u,               // blr x30
        0xA8C17BF0u,               // ldp x16, x30, [sp], #16
        0x910203FFu,               // add sp, sp, #128
        enc_b(stub + 24, resume),  // b back to the instruction after svc
        0xD503201Fu,               // nop
    };
    uint64_t target = (uint64_t)&ik_trampoline;
    memcpy(stub, code, sizeof code);
    memcpy(stub + 32, &target, sizeof target);
}

bool ik_run_guest(char *log, size_t log_size) {
    g_log = log;
    g_log_size = log_size;
    g_log_used = 0;
    if (log_size) log[0] = 0;

    if (g_trace_fd >= 0) close(g_trace_fd);
    g_trace_fd = open(g_trace_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);

    uint32_t flags = 0;
    csops(getpid(), CS_OPS_STATUS, &flags, sizeof flags);
    logf_("cs flags 0x%08x\n", flags);

    if (!ik_jit_ready()) {
        logf_("blocked: no JIT. Enable it with StikDebug, then run again.\n");
        return false;
    }

    size_t page = (size_t)getpagesize();
    install_fault_handler();

    size_t image_size = (size_t)(guest_end - guest_start);
    size_t code_size = (size_t)(guest_code_end - guest_start);
    size_t stubs_at = (image_size + 15) & ~(size_t)15;

    size_t sites = 0;
    for (size_t off = 0; off + 4 <= code_size; off += 4) {
        uint32_t insn;
        memcpy(&insn, guest_start + off, 4);
        if (insn == SVC_80) sites++;
    }

    // The canary (a lone `ret`) lives after the stubs, in the same region.
    size_t canary_at = stubs_at + sites * STUB_SIZE;
    size_t map_size = (canary_at + 4 + page - 1) & ~(page - 1);

    // A script-driven debugger sees our faults before we do, so only use the
    // script protocol while one is attached, and only probe when none is.
    bool attached = debugger_attached();
    logf_("debugger attached: %s\n", attached ? "yes" : "no");
    method_t methods[] = { METHOD_FLIP, METHOD_DUAL, METHOD_SCRIPT };
    size_t first = attached ? 2 : 0;
    size_t last = attached ? 3 : 2;

    static region_t region; // static: must survive siglongjmp
    memset(&region, 0, sizeof region);
    bool found = false;
    for (volatile size_t i = first; i < last && !found; i++) {
        method_t method = methods[i];
        logf_("trying method %d...\n", (int)method);
        g_probing = 1;
        if (sigsetjmp(g_probe, 1) == 0) {
            if (region_alloc(method, map_size, &region)) {
                memcpy(region.rw, guest_start, image_size);
                uint8_t *stub = region.rw + stubs_at;
                for (size_t off = 0; off + 4 <= code_size; off += 4) {
                    uint32_t insn;
                    memcpy(&insn, region.rw + off, 4);
                    if (insn != SVC_80) continue;
                    // Branch offsets match in both views since the layout is identical.
                    write_stub(stub, region.rw + off + 4);
                    uint32_t branch = enc_b(region.rw + off, stub);
                    memcpy(region.rw + off, &branch, 4);
                    stub += STUB_SIZE;
                }
                uint32_t ret = 0xD65F03C0u;
                memcpy(region.rw + canary_at, &ret, 4);
                if (region_seal(method, &region)) {
                    g_mem = region.rx;
                    g_mem_size = map_size;
                    log_protection(region.rx);
                    logf_("canary: calling...\n");
                    ((void (*)(void))(region.rx + canary_at))();
                    logf_("canary: ok (method %d)\n", (int)method);
                    found = true;
                }
            }
        }
        g_probing = 0;
        if (!found) region_free(&region);
    }

    if (!found) {
        logf_("no method worked. In StikDebug, assign the universal script to Brew and enable JIT again.\n");
        return false;
    }

    g_image = region.rx;
    g_image_size = image_size;
    g_exit_code = -1;
    logf_("patched %zu svc sites, entering guest...\n", sites);
    if (setjmp(g_exit) == 0) {
        ((void (*)(void))region.rx)();
    }
    logf_("guest exit code %d\n", g_exit_code);
    region_free(&region);
    return g_exit_code == 0;
}
