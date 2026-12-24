// Milestone 3 probe: can a second shared cache live in this process?
//   1. where the host's own cache sits
//   2. what address space is free and how much can be reserved
//   3. whether code runs from large two-view (RX + RW alias) mappings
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

extern const void *_dyld_get_shared_cache_range(size_t *length);

#define MB          (1ull << 20)
#define SHARED_BASE 0x180000000ull // arm64 shared region base
#define GAPS        5

static sigjmp_buf g_recover;
static volatile sig_atomic_t g_probing;

static void on_fault(int sig, siginfo_t *info, void *context) {
    (void)context;
    ik_log("  FAULT sig %d addr %p\n", sig, info->si_addr);
    if (g_probing) siglongjmp(g_recover, 1);
    signal(sig, SIG_DFL);
}

static void host_cache(void) {
    size_t len = 0;
    const void *base = _dyld_get_shared_cache_range(&len);
    if (!base) { ik_log("host cache: not reported\n"); return; }
    ik_log("host cache: %p + %llu MB\n", base, (unsigned long long)(len / MB));
}

typedef struct { uint64_t at, size; } gap_t;

static void free_gaps(void) {
    gap_t best[GAPS] = { { 0, 0 } };
    vm_address_t at = 0;
    uint64_t previous_end = 0;
    for (;;) {
        vm_size_t size = 0;
        vm_region_basic_info_data_64_t info;
        mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t object = MACH_PORT_NULL;
        if (vm_region_64(mach_task_self(), &at, &size, VM_REGION_BASIC_INFO_64,
                         (vm_region_info_t)&info, &count, &object) != KERN_SUCCESS)
            break;
        uint64_t gap = previous_end && at > previous_end ? at - previous_end : 0;
        for (int i = 0; i < GAPS; i++) {
            if (gap <= best[i].size) continue;
            memmove(&best[i + 1], &best[i], (size_t)(GAPS - 1 - i) * sizeof best[0]);
            best[i] = (gap_t){ previous_end, gap };
            break;
        }
        previous_end = (uint64_t)at + size;
        if ((uint64_t)at + size <= (uint64_t)at) break;
        at += size;
    }
    ik_log("largest gaps between regions:\n");
    for (int i = 0; i < GAPS && best[i].size; i++)
        ik_log("  0x%llx  %llu MB\n", (unsigned long long)best[i].at,
               (unsigned long long)(best[i].size / MB));
    ik_log("last region ends 0x%llx\n", (unsigned long long)previous_end);
}

// VM_FLAGS_FIXED without OVERWRITE fails on occupied space, so this is safe.
static void try_fixed(uint64_t address) {
    vm_address_t at = (vm_address_t)address;
    kern_return_t kr = vm_allocate(mach_task_self(), &at, 16 * MB, VM_FLAGS_FIXED);
    ik_log("fixed 16 MB at 0x%llx: %s (%d)\n", (unsigned long long)address,
           kr == KERN_SUCCESS ? "free" : "refused", kr);
    if (kr == KERN_SUCCESS) vm_deallocate(mach_task_self(), at, 16 * MB);
}

static void largest_reservation(void) {
    uint64_t low = 0, high = 64 * 1024; // in MB
    while (low < high) {
        uint64_t mid = (low + high + 1) / 2;
        void *p = mmap(NULL, (size_t)(mid * MB), PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (p == MAP_FAILED) { high = mid - 1; continue; }
        munmap(p, (size_t)(mid * MB));
        low = mid;
    }
    ik_log("largest single reservation: %llu MB\n", (unsigned long long)low);
}

// Only the first and last page are touched, so this costs almost no memory.
static bool big_jit(uint64_t megabytes) {
    size_t size = (size_t)(megabytes * MB), page = (size_t)getpagesize();
    void *rx = mmap(NULL, size, PROT_READ | PROT_EXEC, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (rx == MAP_FAILED) { ik_log("%llu MB: mmap failed: %s\n", (unsigned long long)megabytes, strerror(errno)); return false; }
    vm_address_t rw = 0;
    vm_prot_t cur = 0, max = 0;
    static volatile bool ok; // static: must survive siglongjmp
    ok = false;
    kern_return_t kr = vm_remap(mach_task_self(), &rw, size, 0, VM_FLAGS_ANYWHERE, mach_task_self(),
                                (vm_address_t)rx, FALSE, &cur, &max, VM_INHERIT_NONE);
    if (kr != KERN_SUCCESS) {
        ik_log("%llu MB: vm_remap failed: %d\n", (unsigned long long)megabytes, kr);
    } else if (mprotect((void *)rw, size, PROT_READ | PROT_WRITE) != 0) {
        ik_log("%llu MB: alias mprotect failed: %s\n", (unsigned long long)megabytes, strerror(errno));
    } else {
        size_t ends[2] = { 0, size - page };
        g_probing = 1;
        if (sigsetjmp(g_recover, 1) == 0) {
            for (int i = 0; i < 2; i++) {
                *(uint32_t *)(rw + ends[i]) = 0xD65F03C0u; // ret
                sys_icache_invalidate((uint8_t *)rx + ends[i], 4);
                ((void (*)(void))((uint8_t *)rx + ends[i]))();
            }
            ok = true;
        }
        g_probing = 0;
        ik_log("%llu MB two-view mapping at %p: %s\n", (unsigned long long)megabytes, rx, ok ? "runs" : "FAILED");
    }
    if (rw) vm_deallocate(mach_task_self(), rw, size);
    munmap(rx, size);
    return ok;
}

bool ik_probe(char *log, size_t log_size) {
    ik_begin_log(log, log_size);
    host_cache();
    free_gaps();
    try_fixed(SHARED_BASE);
    largest_reservation();

    if (!ik_jit_ready()) { ik_log("large JIT test skipped: no JIT\n"); return false; }
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_fault;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);

    const uint64_t sizes[] = { 16, 256, 1024, 4096 };
    bool first_ok = false;
    for (size_t i = 0; i < sizeof sizes / sizeof sizes[0]; i++) {
        bool ok = big_jit(sizes[i]);
        if (i == 0) first_ok = ok;
    }
    return first_ok;
}
