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

// Three ways to turn a no-access page into runnable code. FLIP changes the
// protection of the page in place; the other two never do.
typedef enum { FILL_FLIP, FILL_FRESH, FILL_MOVE, FILL_METHODS } fill_t;
static const char *const k_fill_names[] = { "mprotect in place", "fresh RX page on top", "move a filled page in" };
static fill_t g_method;

static void code_bytes(uint32_t *insn) {
    insn[0] = 0xF9400000u; // ldr x0, [x0]
    insn[1] = 0xD65F03C0u; // ret
}

// Writes the code through a temporary RW alias of `page`.
static bool write_through_alias(uint8_t *page) {
    vm_address_t rw = 0;
    vm_prot_t cur = 0, max = 0;
    if (vm_remap(mach_task_self(), &rw, g_page, 0, VM_FLAGS_ANYWHERE, mach_task_self(),
                 (vm_address_t)page, FALSE, &cur, &max, VM_INHERIT_NONE) != KERN_SUCCESS)
        return false;
    bool ok = mprotect((void *)rw, g_page, PROT_READ | PROT_WRITE) == 0;
    if (ok) code_bytes((uint32_t *)rw);
    vm_deallocate(mach_task_self(), rw, g_page);
    return ok;
}

static bool fill_code(uint8_t *target) {
    if (g_method == FILL_FLIP)
        return write_through_alias(target) && mprotect(target, g_page, PROT_READ | PROT_EXEC) == 0;

    if (g_method == FILL_FRESH)
        return mmap(target, g_page, PROT_READ | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) == target &&
               write_through_alias(target);

    uint8_t *staging = mmap(NULL, g_page, PROT_READ | PROT_EXEC, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (staging == MAP_FAILED) return false;
    bool ok = write_through_alias(staging);
    if (ok) {
        sys_icache_invalidate(staging, 8);
        vm_address_t at = (vm_address_t)target;
        vm_prot_t cur = 0, max = 0;
        ok = vm_remap(mach_task_self(), &at, g_page, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE,
                      mach_task_self(), (vm_address_t)staging, FALSE, &cur, &max,
                      VM_INHERIT_NONE) == KERN_SUCCESS;
    }
    munmap(staging, g_page);
    return ok;
}

static bool fill_page(size_t index) {
    uint8_t *target = g_base + index * g_page;
    if (is_code_page(index)) {
        if (!fill_code(target)) return false;
        sys_icache_invalidate(target, 8);
    } else {
        if (mprotect(target, g_page, PROT_READ | PROT_WRITE) != 0) return false;
        *(uint64_t *)target = index;
    }
    g_done[index] = 1;
    g_filled++;
    return true;
}

static void log_protection(const void *addr) {
    vm_address_t at = (vm_address_t)addr;
    vm_size_t size = 0;
    vm_region_basic_info_data_64_t info;
    mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t object = MACH_PORT_NULL;
    if (vm_region_64(mach_task_self(), &at, &size, VM_REGION_BASIC_INFO_64,
                     (vm_region_info_t)&info, &count, &object) == KERN_SUCCESS)
        ik_log("  protection %d, max %d\n", info.protection, info.max_protection);
}

// A first touch is filled and retried. Anything else is a real fault.
static void on_fault(int sig, siginfo_t *info, void *context) {
    (void)context;
    uint8_t *addr = info->si_addr;
    if (addr >= g_base && addr < g_base + g_size) {
        size_t index = (size_t)(addr - g_base) / g_page;
        if (!g_done[index] && fill_page(index)) return;
    }
    ik_log("  FAULT sig %d addr %p after %zu fills\n", sig, info->si_addr, g_filled);
    if (g_probing) siglongjmp(g_recover, 1);
    signal(sig, SIG_DFL);
}

// Runs one code page that loads from one data page; both start untouched.
static bool run_pair(size_t pair) {
    size_t data_index = (2 * pair + 1) * g_stride;
    uint8_t *code = g_base + 2 * pair * g_stride * g_page;
    uint64_t *data = (uint64_t *)(g_base + data_index * g_page);
    uint64_t got = ((uint64_t (*)(const void *))code)(data);
    data[1] = got; // data stays writable
    return got == data_index && data[1] == data_index;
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

    static volatile size_t pairs; // static: must survive siglongjmp
    static volatile int winner;
    static volatile bool ok;
    winner = -1;
    for (volatile int m = 0; m < FILL_METHODS; m++) {
        g_method = (fill_t)m;
        ik_log("method %d, %s:\n", m, k_fill_names[m]);
        bool works = false;
        g_probing = 1;
        if (sigsetjmp(g_recover, 1) == 0) works = run_pair((size_t)m);
        g_probing = 0;
        log_protection(g_base + 2 * (size_t)m * g_stride * g_page);
        ik_log("  %s\n", works ? "runs" : "failed");
        if (works && winner < 0) winner = m;
    }
    if (winner < 0) {
        ik_log("lazy loading: FAILED\n");
        munmap(g_base, g_size);
        free(g_done);
        return false;
    }

    g_method = (fill_t)winner;
    g_filled = 0;
    uint64_t before = footprint_mb();
    ik_log("bulk test with method %d, footprint %llu MB\n", (int)winner, (unsigned long long)before);
    pairs = 0;
    ok = false;
    uint64_t start = mach_absolute_time();
    g_probing = 1;
    if (sigsetjmp(g_recover, 1) == 0) {
        for (size_t i = FILL_METHODS; i < PAIRS; i++) {
            if (!run_pair(i)) { ik_log("wrong value at pair %zu\n", i); break; }
            pairs++;
            if (pairs % 512 == 0) ik_log("%zu pairs ok\n", (size_t)pairs);
        }
        ok = pairs == PAIRS - FILL_METHODS;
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
