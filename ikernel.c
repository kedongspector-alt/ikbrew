// Milestone 1: trap a guest's `svc #0x80` without seccomp by patching each one
// into a branch to a stub that calls our own dispatcher.
#include "ikernel.h"

#include <errno.h>
#include <fcntl.h>
#include <libkern/OSCacheControl.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/ucontext.h>
#include <unistd.h>

extern int csops(pid_t pid, unsigned int ops, void *useraddr, size_t usersize);
#define CS_OPS_STATUS 0
#define CS_DEBUGGED   0x10000000u

extern const uint8_t guest_start[], guest_code_end[], guest_end[];
extern void ik_trampoline(void);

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

// Records where we faulted, then returns so the default action still crashes.
static void on_fault(int sig, siginfo_t *info, void *context) {
    ucontext_t *uc = context;
    uint64_t pc = uc->uc_mcontext->__ss.__pc;
    uint64_t base = (uint64_t)g_mem;
    logf_("FAULT sig %d addr %p pc 0x%llx\n", sig, info->si_addr, (unsigned long long)pc);
    if (pc >= base && pc - base < g_mem_size)
        logf_("pc is mapping+0x%llx\n", (unsigned long long)(pc - base));
}

static void install_fault_handler(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_fault;
    sa.sa_flags = SA_SIGINFO | SA_RESETHAND;
    sigemptyset(&sa.sa_mask);
    const int sigs[] = { SIGSEGV, SIGBUS, SIGILL, SIGTRAP };
    for (size_t i = 0; i < sizeof sigs / sizeof sigs[0]; i++) sigaction(sigs[i], &sa, NULL);
}

// Smallest possible JIT test: one `ret` on its own page. Separates "this phone
// will not run our pages" from "our patching is wrong".
static bool canary(size_t page) {
    uint32_t *p = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (p == MAP_FAILED) { logf_("canary mmap failed: %s\n", strerror(errno)); return false; }
    p[0] = 0xD65F03C0u; // ret
    if (mprotect(p, page, PROT_READ | PROT_EXEC) != 0) {
        logf_("canary mprotect failed: %s\n", strerror(errno));
        munmap(p, page);
        return false;
    }
    sys_icache_invalidate(p, 4);
    g_mem = (const uint8_t *)p;
    g_mem_size = page;
    logf_("canary: calling...\n");
    ((void (*)(void))p)();
    logf_("canary: ok\n");
    munmap(p, page);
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
    if (!canary(page)) return false;

    size_t image_size = (size_t)(guest_end - guest_start);
    size_t code_size = (size_t)(guest_code_end - guest_start);
    size_t stubs_at = (image_size + 15) & ~(size_t)15;

    size_t sites = 0;
    for (size_t off = 0; off + 4 <= code_size; off += 4) {
        uint32_t insn;
        memcpy(&insn, guest_start + off, 4);
        if (insn == SVC_80) sites++;
    }

    size_t map_size = (stubs_at + sites * STUB_SIZE + page - 1) & ~(page - 1);
    uint8_t *mem = mmap(NULL, map_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (mem == MAP_FAILED) { logf_("mmap failed: %s\n", strerror(errno)); return false; }
    memcpy(mem, guest_start, image_size);

    uint8_t *stub = mem + stubs_at;
    for (size_t off = 0; off + 4 <= code_size; off += 4) {
        uint32_t insn;
        memcpy(&insn, mem + off, 4);
        if (insn != SVC_80) continue;
        write_stub(stub, mem + off + 4);
        uint32_t branch = enc_b(mem + off, stub);
        memcpy(mem + off, &branch, 4);
        stub += STUB_SIZE;
    }
    logf_("patched %zu svc sites\n", sites);

    if (mprotect(mem, map_size, PROT_READ | PROT_EXEC) != 0) {
        logf_("mprotect RX failed: %s\n", strerror(errno));
        munmap(mem, map_size);
        return false;
    }
    sys_icache_invalidate(mem, map_size);

    g_image = mem;
    g_image_size = image_size;
    g_exit_code = -1;
    g_mem = mem;
    g_mem_size = map_size;
    logf_("entering guest...\n");
    if (setjmp(g_exit) == 0) {
        ((void (*)(void))mem)();
    }
    logf_("guest exit code %d\n", g_exit_code);
    munmap(mem, map_size);
    return g_exit_code == 0;
}
