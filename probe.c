// Milestone 11 probe. Each guest process needs its own copy of the shared
// cache, and only one 4882 MB reservation fits. Can copies exist without any
// reservation, as pages mapped one by one at fixed addresses?
#include "ikernel.h"

#include <errno.h>
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define MB        (1ull << 20)
#define SPAN      (4882ull * MB)
#define PAGES     1500 // per copy, about what a small program touches
#define COPIES    6

static const uint64_t k_bases[COPIES] = { 0x400000000ull, 0x600000000ull, 0x800000000ull,
                                          0xA00000000ull, 0xC00000000ull, 0xE00000000ull };

static sigjmp_buf g_recover;
static volatile sig_atomic_t g_probing;

static void on_fault(int sig, siginfo_t *info, void *context) {
    (void)context;
    ik_log("  FAULT sig %d addr %p\n", sig, info->si_addr);
    if (g_probing) siglongjmp(g_recover, 1);
    signal(sig, SIG_DFL);
}

// Fixed, without overwriting anything that is already there.
static bool claim(uint64_t address, size_t size, int prot) {
    vm_address_t at = (vm_address_t)address;
    return vm_allocate(mach_task_self(), &at, size, VM_FLAGS_FIXED) == KERN_SUCCESS &&
           mprotect((void *)address, size, prot) == 0;
}

// One runnable page at `address` that returns `value`, built the working way:
// a fresh RX mapping written through an alias.
static bool code_page(uint64_t address, uint16_t value, size_t page) {
    if (mmap((void *)address, page, PROT_READ | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) !=
        (void *)address)
        return false;
    vm_address_t rw = 0;
    vm_prot_t cur = 0, max = 0;
    if (vm_remap(mach_task_self(), &rw, page, 0, VM_FLAGS_ANYWHERE, mach_task_self(), (vm_address_t)address,
                 FALSE, &cur, &max, VM_INHERIT_NONE) != KERN_SUCCESS ||
        mprotect((void *)rw, page, PROT_READ | PROT_WRITE) != 0)
        return false;
    ((uint32_t *)rw)[0] = 0x52800000u | ((uint32_t)value << 5); // mov w0, #value
    ((uint32_t *)rw)[1] = 0xD65F03C0u;                          // ret
    vm_deallocate(mach_task_self(), rw, page);
    sys_icache_invalidate((void *)address, 8);
    return true;
}

bool ik_probe(char *log, size_t log_size) {
    ik_begin_log(log, log_size);
    if (!ik_jit_ready()) { ik_log("blocked: no JIT. Enable it with StikDebug.\n"); return false; }
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_fault;
    sa.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);

    size_t page = (size_t)getpagesize();
    size_t stride = (size_t)(SPAN / page / PAGES) * page;
    static volatile int good; // static: must survive siglongjmp
    good = 0;

    for (int copy = 0; copy < COPIES; copy++) {
        uint64_t base = k_bases[copy];
        ik_log("copy %d at 0x%llx:\n", copy, (unsigned long long)base);
        bool ok = true;
        g_probing = 1;
        if (sigsetjmp(g_recover, 1) == 0) {
            // Both ends of the span must be usable addresses.
            ok = claim(base + SPAN - page, page, PROT_READ | PROT_WRITE);
            if (!ok) ik_log("  end of span refused\n");
            for (int i = 0; ok && i < PAGES; i++) {
                uint64_t at = base + (uint64_t)i * stride;
                if (i % 2 == 0) {
                    uint16_t value = (uint16_t)(copy * 1000 + i);
                    ok = code_page(at, value, page) && ((int (*)(void))at)() == value;
                } else {
                    ok = claim(at, page, PROT_READ | PROT_WRITE);
                    if (ok) *(uint64_t *)at = at;
                }
                if (!ok) ik_log("  page %d failed: %s\n", i, strerror(errno));
            }
        } else {
            ok = false;
        }
        g_probing = 0;
        if (ok) good++;
        ik_log("  %s\n", ok ? "1500 pages mapped, code runs" : "FAILED");
    }

    // Every copy stays mapped above, so this checks they really coexist.
    void *room = mmap(NULL, 1024 * MB, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    ik_log("another 1024 MB reservation: %s\n", room == MAP_FAILED ? strerror(errno) : "ok");
    if (room != MAP_FAILED) munmap(room, 1024 * MB);
    ik_log("copies that work: %d of %d\n", (int)good, COPIES);

    // Release everything, so the other buttons still have their room.
    for (int copy = 0; copy < COPIES; copy++) {
        for (int i = 0; i < PAGES; i++) munmap((void *)(k_bases[copy] + (uint64_t)i * stride), page);
        munmap((void *)(k_bases[copy] + SPAN - page), page);
    }
    return good >= 2;
}
