// Lazy-loading probe: reserve a shared-cache-sized region with no access, fill
// each page the first time it is touched, and measure what that costs.
#include "ikernel.h"

#include <errno.h>
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

extern const void *_dyld_get_shared_cache_range(size_t *length);

#define MB    (1ull << 20)
#define PAIRS 2048 // one code page plus one data page each

// The region and which of its pages have been filled.
static uint8_t *g_base;
static size_t g_size, g_page, g_stride, g_filled;
static uint8_t *g_done; // one byte per page
static sigjmp_buf g_recover;
static volatile sig_atomic_t g_probing;

// Stands in for "copy this page out of the guest's cache file". Pages alternate
// (by sample number) between code that loads through x0 and data.
static bool is_code_page(size_t page_index) { return (page_index / g_stride) % 2 == 0; }

static bool fill_page(size_t index) {
    uint8_t *target = g_base + index * g_page;
    vm_address_t rw = 0;
    vm_prot_t cur = 0, max = 0;
    if (vm_remap(mach_task_self(), &rw, g_page, 0, VM_FLAGS_ANYWHERE, mach_task_self(),
                 (vm_address_t)target, FALSE, &cur, &max, VM_INHERIT_NONE) != KERN_SUCCESS)
        return false;
    bool ok = mprotect((void *)rw, g_page, PROT_READ | PROT_WRITE) == 0;
    bool code = is_code_page(index);
    if (ok) {
        if (code) {
            uint32_t *insn = (uint32_t *)rw;
            insn[0] = 0xF9400000u; // ldr x0, [x0]
            insn[1] = 0xD65F03C0u; // ret
        } else {
            *(uint64_t *)rw = index;
        }
    }
    vm_deallocate(mach_task_self(), rw, g_page);
    if (!ok || mprotect(target, g_page, code ? PROT_READ | PROT_EXEC : PROT_READ | PROT_WRITE) != 0)
        return false;
    if (code) sys_icache_invalidate(target, 8);
    g_done[index] = 1;
    g_filled++;
    return true;
}

// A first touch is filled and retried. Anything else is a real fault.
static void on_fault(int sig, siginfo_t *info, void *context) {
    (void)context;
    uint8_t *addr = info->si_addr;
    if (addr >= g_base && addr < g_base + g_size) {
        size_t index = (size_t)(addr - g_base) / g_page;
        if (!g_done[index] && fill_page(index)) return;
    }
    ik_log("FAULT sig %d addr %p after %zu fills (%s)\n", sig, info->si_addr, g_filled, strerror(errno));
    if (g_probing) siglongjmp(g_recover, 1);
    signal(sig, SIG_DFL);
}

static uint64_t footprint_mb(void) {
    task_vm_info_data_t info;
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &count) != KERN_SUCCESS) return 0;
    return info.phys_footprint / MB;
}

bool ik_probe(char *log, size_t log_size) {
    ik_begin_log(log, log_size);
    if (!ik_jit_ready()) { ik_log("blocked: no JIT. Enable it with StikDebug.\n"); return false; }

    size_t cache = 0;
    if (!_dyld_get_shared_cache_range(&cache) || !cache) { ik_log("host cache size unknown\n"); return false; }
    g_page = (size_t)getpagesize();
    g_size = (cache + g_page - 1) & ~(g_page - 1);
    g_stride = g_size / g_page / (PAIRS * 2);
    g_filled = 0;
    if (!g_stride) { ik_log("region too small for this test\n"); return false; }

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_fault;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);

    ik_log("reserving %llu MB with no access...\n", (unsigned long long)(g_size / MB));
    // RX first so execute stays allowed later, then take all access away.
    void *base = mmap(NULL, g_size, PROT_READ | PROT_EXEC, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (base == MAP_FAILED) { ik_log("mmap failed: %s\n", strerror(errno)); return false; }
    g_base = base;
    g_done = calloc(g_size / g_page, 1);
    if (!g_done || mprotect(g_base, g_size, PROT_NONE) != 0) {
        ik_log("setup failed: %s\n", strerror(errno));
        free(g_done);
        munmap(g_base, g_size);
        return false;
    }

    uint64_t before = footprint_mb();
    ik_log("footprint before: %llu MB\n", (unsigned long long)before);
    static volatile size_t pairs; // static: must survive siglongjmp
    static volatile bool ok;
    pairs = 0;
    ok = false;
    uint64_t start = mach_absolute_time();
    g_probing = 1;
    if (sigsetjmp(g_recover, 1) == 0) {
        for (size_t i = 0; i < PAIRS; i++) {
            size_t data_index = (2 * i + 1) * g_stride;
            uint8_t *code = g_base + 2 * i * g_stride * g_page;
            uint64_t *data = (uint64_t *)(g_base + data_index * g_page);
            // Calling faults on the code page, then its load faults on the data page.
            uint64_t got = ((uint64_t (*)(const void *))code)(data);
            data[1] = got; // data stays writable
            if (got != data_index || data[1] != data_index) {
                ik_log("wrong value at pair %zu\n", i);
                break;
            }
            pairs++;
            if (pairs % 512 == 0) ik_log("%zu pairs ok\n", (size_t)pairs);
        }
        ok = pairs == PAIRS;
    }
    g_probing = 0;

    mach_timebase_info_data_t base_info;
    mach_timebase_info(&base_info);
    uint64_t ms = (mach_absolute_time() - start) * base_info.numer / base_info.denom / 1000000;
    uint64_t after = footprint_mb();
    ik_log("filled %zu pages (%llu MB) in %llu ms\n", g_filled,
           (unsigned long long)(g_filled * g_page / MB), (unsigned long long)ms);
    ik_log("footprint after: %llu MB (+%lld)\n", (unsigned long long)after, (long long)(after - before));
    ik_log("lazy loading: %s\n", ok ? "WORKS" : "FAILED");

    munmap(g_base, g_size);
    free(g_done);
    return ok;
}
