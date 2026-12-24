// Milestone 3 probe: can a second shared cache live in this process?
//   1. where the host's own cache sits
//   2. what address space is free and how much can be reserved
//   3. whether code runs from large two-view (RX + RW alias) mappings
#include "ikernel.h"

#include <errno.h>
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <TargetConditionals.h>
#if TARGET_OS_IPHONE
#include <os/proc.h>
#endif
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

extern const void *_dyld_get_shared_cache_range(size_t *length);

#define MB          (1ull << 20)
#define SHARED_BASE 0x180000000ull // arm64 shared region base
#define GAPS        5
#define WINDOW      (64 * MB)
#define CS_OPS_ENTITLEMENTS_BLOB 7

extern int csops(pid_t pid, unsigned int ops, void *useraddr, size_t usersize);

static sigjmp_buf g_recover;
static volatile sig_atomic_t g_probing;

static void on_fault(int sig, siginfo_t *info, void *context) {
    (void)context;
    ik_log("  FAULT sig %d addr %p\n", sig, info->si_addr);
    if (g_probing) siglongjmp(g_recover, 1);
    signal(sig, SIG_DFL);
}

// What the signer actually left in the app, which may differ from what we asked for.
static void entitlements(void) {
    static uint8_t blob[16384];
    if (csops(getpid(), CS_OPS_ENTITLEMENTS_BLOB, blob, sizeof blob - 1) != 0) {
        ik_log("entitlements: unreadable (%s)\n", strerror(errno));
    } else {
        size_t len = ((size_t)blob[4] << 24) | ((size_t)blob[5] << 16) | ((size_t)blob[6] << 8) | blob[7];
        if (len < 8 || len >= sizeof blob) len = 8;
        blob[len] = 0;
        const char *xml = (const char *)blob + 8;
        ik_log("increased-memory-limit: %s\n", strstr(xml, "increased-memory-limit") ? "signed in" : "absent");
        ik_log("extended-virtual-addressing: %s\n", strstr(xml, "extended-virtual-addressing") ? "signed in" : "absent");
    }
#if TARGET_OS_IPHONE
    ik_log("memory available: %llu MB\n", (unsigned long long)(os_proc_available_memory() / MB));
#endif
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

// A region the size of a shared cache, written through one small RW window at a
// time, then executed after every window is gone.
static bool windowed_jit(size_t size) {
    size_t page = (size_t)getpagesize();
    size = (size + page - 1) & ~(page - 1);
    unsigned long long mb = size / MB;
    ik_log("windowed %llu MB: reserving...\n", mb);
    void *rx = mmap(NULL, size, PROT_READ | PROT_EXEC, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (rx == MAP_FAILED) { ik_log("windowed %llu MB: mmap failed: %s\n", mb, strerror(errno)); return false; }

    static volatile bool ok; // static: must survive siglongjmp
    ok = true;
    size_t windows = 0;
    ik_log("writing through windows...\n");
    for (size_t off = 0; off < size && ok; off += WINDOW) {
        size_t len = size - off < WINDOW ? size - off : (size_t)WINDOW;
        vm_address_t rw = 0;
        vm_prot_t cur = 0, max = 0;
        kern_return_t kr = vm_remap(mach_task_self(), &rw, len, 0, VM_FLAGS_ANYWHERE, mach_task_self(),
                                    (vm_address_t)rx + off, FALSE, &cur, &max, VM_INHERIT_NONE);
        if (kr != KERN_SUCCESS || mprotect((void *)rw, len, PROT_READ | PROT_WRITE) != 0) {
            ik_log("window %zu failed (%d)\n", windows, kr);
            ok = false;
        } else {
            *(uint32_t *)rw = 0xD65F03C0u; // ret
            // Flush only what was written. Flushing the whole region faults in
            // every page of it, which is enough to get the app killed.
            sys_icache_invalidate((uint8_t *)rx + off, 4);
            windows++;
        }
        if (rw) vm_deallocate(mach_task_self(), rw, len);
    }

    if (ok) {
        ik_log("calling %zu windows...\n", windows);
        g_probing = 1;
        if (sigsetjmp(g_recover, 1) == 0) {
            for (size_t off = 0; off < size; off += WINDOW)
                ((void (*)(void))((uint8_t *)rx + off))();
        } else {
            ok = false;
        }
        g_probing = 0;
    }
    ik_log("windowed %llu MB, %zu windows: %s\n", mb, windows, ok ? "runs" : "FAILED");
    munmap(rx, size);
    return ok;
}

bool ik_probe(char *log, size_t log_size) {
    ik_begin_log(log, log_size);
    entitlements();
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

    const uint64_t sizes[] = { 16, 1024 };
    bool first_ok = false;
    for (size_t i = 0; i < sizeof sizes / sizeof sizes[0]; i++) {
        bool ok = big_jit(sizes[i]);
        if (i == 0) first_ok = ok;
    }
    size_t cache = 0;
    if (!_dyld_get_shared_cache_range(&cache) || !cache) return false;
    return windowed_jit(cache) && first_ok;
}
