// SPDX-License-Identifier: GPL-3.0-or-later
#include "cache.h"
#include "ikernel.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define MAX_REGIONS 512
#define MAX_FILES   128
#define PAGE_MAX    (1u << 14)
#define SVC_80      0xD4001001u
#define MRS_TPIDRRO 0xD53BD060u
#define BRK(imm)    (0xD4200000u | ((uint32_t)(imm) << 5))

// Header offsets, from dyld's include/mach-o/dyld_cache_format.h.
#define HDR_SHARED_REGION_START 224
#define HDR_MAPPING_SLIDE       312 // offset, count
#define HDR_DYNAMIC_DATA        496 // offset, max size
#define HDR_SIZE                512

typedef struct {
    uint64_t address, size, file_offset, slide_offset, slide_size, flags;
    uint32_t max_prot, init_prot;
} file_mapping;

typedef struct {
    uint32_t version, page_size, page_starts_count, pad;
    uint64_t value_add;
    uint16_t page_starts[];
} slide_info5;

typedef struct {
    uint64_t address, size, file_offset;
    int fd;
    uint32_t prot;
    slide_info5 *slide;
} region;

static region g_regions[MAX_REGIONS];
static int g_region_count, g_fds[MAX_FILES], g_fd_count;
static uint64_t g_low, g_span, g_dynamic_at, g_dynamic_size;
typedef struct {
    uint8_t *state;  // one byte per page, 1 = filled; NULL = copy not in use
    uint8_t *wanted; // protection the guest asked for, plus 1; 0 = none
    uint64_t filled, code_filled;
    uint64_t base;   // where it goes, chosen when the copy is made
} copy_t;
static copy_t g_copies[CACHE_COPIES];
#define COPY_BASE(i) (g_copies[i].base)
#define SEARCH_LOW   0x300000000ull
#define SEARCH_TO    0x1000000000ull
#define SEARCH_STEP  0x1000000ull // gaps can be only just large enough
static size_t g_page;
static pthread_mutex_t g_lock = PTHREAD_RECURSIVE_MUTEX_INITIALIZER;
static char g_main_file[1024];

const char *cache_path(void) { return g_main_file; }

uint8_t *cache_base(int copy) { return (uint8_t *)COPY_BASE(copy); }
size_t cache_span(void) { return (size_t)g_span; }

// The copy an address falls in, or -1.
static int copy_of(uint64_t address) {
    for (int i = 0; i < CACHE_COPIES; i++)
        if (g_copies[i].state && address >= COPY_BASE(i) && address - COPY_BASE(i) < g_span) return i;
    return -1;
}

static bool read_at(int fd, void *to, size_t len, uint64_t at) {
    return pread(fd, to, len, (off_t)at) == (ssize_t)len;
}

static bool add_file(const char *path, uint64_t *dynamic_at, uint64_t *dynamic_size) {
    uint8_t header[HDR_SIZE];
    int fd = open(path, O_RDONLY);
    if (fd < 0) return false;
    if (!read_at(fd, header, sizeof header, 0) || memcmp(header, "dyld_v1", 7) != 0 || g_fd_count == MAX_FILES) {
        close(fd);
        return true; // not a cache file (map, atlas, symbols)
    }
    g_fds[g_fd_count++] = fd;

    uint32_t table[2];
    memcpy(table, header + HDR_MAPPING_SLIDE, sizeof table);
    uint64_t region_start, dynamic[2];
    memcpy(&region_start, header + HDR_SHARED_REGION_START, 8);
    memcpy(dynamic, header + HDR_DYNAMIC_DATA, sizeof dynamic);
    bool main_file = !strchr(strrchr(path, '/'), '.');
    if (main_file) strlcpy(g_main_file, path, sizeof g_main_file);
    if (main_file && dynamic[1]) {
        *dynamic_at = region_start + dynamic[0];
        *dynamic_size = dynamic[1];
    }

    for (uint32_t i = 0; i < table[1]; i++) {
        file_mapping m;
        if (g_region_count == MAX_REGIONS || !read_at(fd, &m, sizeof m, table[0] + i * sizeof m)) return false;
        if (!m.size || m.address < 0x180000000ull) continue; // local symbol files
        region r = { m.address, m.size, m.file_offset, fd, m.init_prot, NULL };
        if (m.slide_size) {
            r.slide = malloc((size_t)m.slide_size);
            if (!r.slide || !read_at(fd, r.slide, (size_t)m.slide_size, m.slide_offset)) return false;
            if (r.slide->version != 5 || r.slide->page_size != g_page) {
                ik_log("unsupported slide info: version %u, page %u\n", r.slide->version, r.slide->page_size);
                return false;
            }
        }
        g_regions[g_region_count++] = r;
    }
    return true;
}

static bool scan(const char *dir, uint64_t *dynamic_at, uint64_t *dynamic_size) {
    DIR *d = opendir(dir);
    if (!d) return false;
    struct dirent *e;
    bool ok = true;
    while (ok && (e = readdir(d))) {
        if (strncmp(e->d_name, "dyld_shared_cache_arm64e", 24) != 0 || strstr(e->d_name, ".symbols")) continue;
        char path[1024];
        snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
        ok = add_file(path, dynamic_at, dynamic_size);
    }
    closedir(d);
    return ok && g_region_count > 0;
}

bool cache_open(void) {
    // Opening twice would run out of file slots and miss the main file.
    if (g_region_count) {
        ik_log("an earlier program is still running: close and reopen Brew first\n");
        return false;
    }
    g_page = (size_t)getpagesize();
    g_dynamic_at = g_dynamic_size = 0;
    if (g_page > PAGE_MAX ||
        (!scan("/System/Cryptexes/OS/System/Library/Caches/com.apple.dyld", &g_dynamic_at, &g_dynamic_size) &&
         !scan("/System/Cryptexes/OS/System/Library/dyld", &g_dynamic_at, &g_dynamic_size))) {
        ik_log("cache: could not read the cache files\n");
        cache_close();
        return false;
    }
    g_low = UINT64_MAX;
    uint64_t high = 0;
    for (int i = 0; i < g_region_count; i++) {
        region *r = &g_regions[i];
        if (r->address < g_low) g_low = r->address;
        if (r->address + r->size > high) high = r->address + r->size;
        if (r->address % g_page || r->file_offset % g_page) { ik_log("cache: unaligned mapping\n"); cache_close(); return false; }
    }
    g_dynamic_size = (g_dynamic_size + g_page - 1) & ~(uint64_t)(g_page - 1);
    if (g_dynamic_at && g_dynamic_at + g_dynamic_size > high) high = g_dynamic_at + g_dynamic_size;
    g_span = high - g_low;
    if (!g_dynamic_at) {
        ik_log("cache: %d files, but not the main one\n", g_fd_count);
        cache_close();
        return false;
    }
    ik_log("cache: %d files, %d mappings, %llu MB per copy\n", g_fd_count, g_region_count,
           (unsigned long long)(g_span >> 20));
    return true;
}

// The first span of addresses with nothing in it. It cannot be reserved (the
// phone's limit on mapped memory is little more than one span), and the app's
// own memory lands somewhere else on every launch, so look each time.
static uint64_t free_span_in(uint64_t base, uint64_t to) {
    while (base + g_span <= to) {
        uint64_t end = 0;
        for (int i = 0; i < CACHE_COPIES; i++) // other copies are mostly unmapped
            if (g_copies[i].state && base < COPY_BASE(i) + g_span && COPY_BASE(i) < base + g_span)
                end = COPY_BASE(i) + g_span;
        if (!end) {
            vm_address_t at = (vm_address_t)base;
            vm_size_t size = 0;
            vm_region_basic_info_data_64_t info;
            mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
            mach_port_t object = MACH_PORT_NULL;
            // Finds the region holding `at`, or the next one above it.
            if (vm_region_64(mach_task_self(), &at, &size, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info,
                             &count, &object) != KERN_SUCCESS || (uint64_t)at >= base + g_span) {
                // Empty is not enough: addresses past the app's limit look empty too.
                void *last = (void *)(base + g_span - g_page);
                if (mmap(last, g_page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) == last) {
                    munmap(last, g_page);
                    return base;
                }
                ik_log("cache: %p is past this app's address limit (%s)\n", last, strerror(errno));
                return 0; // and so is everything above
            }
            end = (uint64_t)at + size;
            ik_log("cache: 0x%llx is taken (0x%llx, size 0x%llx, prot %d/%d)\n", (unsigned long long)base,
                   (unsigned long long)at, (unsigned long long)size, info.protection, info.max_protection);
        }
        uint64_t next = (end + SEARCH_STEP - 1) & ~(SEARCH_STEP - 1);
        base = next > base ? next : base + SEARCH_STEP;
    }
    return 0;
}

static uint64_t free_span(void) {
    uint64_t base = free_span_in(SEARCH_LOW, SEARCH_TO); // packed from the bottom, so all copies fit
    if (!base) ik_log("cache: no free span of %llu MB. More than one program needs the Extended Virtual "
                      "Addressing entitlement.\n", (unsigned long long)(g_span >> 20));
    return base;
}

static bool copy_start(int i) {
    copy_t *c = &g_copies[i];
    if (!(c->base = free_span())) return false;
    c->filled = c->code_filled = 0;
    c->state = calloc((size_t)(g_span / g_page) + 1, 1);
    c->wanted = calloc((size_t)(g_span / g_page) + 1, 1);
    return c->state && c->wanted;
}

int cache_new(void) {
    for (int i = 0; i < CACHE_COPIES; i++) {
        if (g_copies[i].state) continue;
        return copy_start(i) ? i : -1;
    }
    return -1;
}

void cache_drop(int i) {
    copy_t *c = &g_copies[i];
    pthread_mutex_lock(&g_lock);
    if (c->state)
        for (uint64_t page = 0; page < g_span / g_page; page++)
            if (c->state[page]) munmap((void *)(COPY_BASE(i) + page * g_page), g_page);
    free(c->state);
    free(c->wanted);
    c->state = c->wanted = NULL;
    pthread_mutex_unlock(&g_lock);
}

void cache_close(void) {
    for (int i = 0; i < CACHE_COPIES; i++) cache_drop(i);
    for (int i = 0; i < g_region_count; i++) free(g_regions[i].slide);
    for (int i = 0; i < g_fd_count; i++) close(g_fds[i]);
    g_region_count = g_fd_count = 0;
}

// The kernel normally writes a small "dynamic data" block after the cache.
// dyld requires it. Layout (DyldSharedCache::DynamicRegion): 16 byte magic,
// then the id of the cache file, which dyld turns back into a path with
// fsgetpath (we answer that call, so any non-zero id will do), then offsets of
// two strings stored after the 80 byte structure.
static void write_dynamic_data(uint8_t *page) {
    static const uint64_t file_id[2] = { 1, 1 };
    static const uint32_t where[2] = { 80, 112 };
    memcpy(page, "dyld_data    v3", 16);
    memcpy(page + 16, file_id, sizeof file_id);
    memcpy(page + 32, where, sizeof where);
    strlcpy((char *)page + where[0], "/System/Cryptexes/OS", where[1] - where[0]);
    strlcpy((char *)page + where[1], g_main_file, g_page - where[1]);
}

// Version 5 chains: each pointer holds an offset from value_add and the distance
// (in 8 byte steps) to the next one. Pointer signing is off in our arm64
// process, so authenticated pointers are stored unsigned.
static void rebase_page(uint8_t *page, const slide_info5 *info, uint64_t page_index, uint64_t slide) {
    if (page_index >= info->page_starts_count) return;
    uint32_t off = info->page_starts[page_index];
    if (off == 0xFFFF) return;
    while (off + 8 <= g_page) {
        uint64_t raw;
        memcpy(&raw, page + off, 8);
        bool auth = raw >> 63;
        uint64_t next = (raw >> 52) & 0x7FF;
        uint64_t value = info->value_add + (raw & 0x3FFFFFFFFull) + slide;
        if (!auth) value |= ((raw >> 34) & 0xFF) << 56;
        memcpy(page + off, &value, 8);
        if (!next) break;
        off += (uint32_t)next * 8;
    }
}

static void patch_code(uint32_t *insn) {
    for (size_t i = 0; i < g_page / 4; i++) {
        if (insn[i] == SVC_80) insn[i] = BRK(CACHE_BRK_SVC);
        else if ((insn[i] & ~0x1Fu) == MRS_TPIDRRO && (insn[i] & 0x1F) != 31)
            insn[i] = BRK(CACHE_BRK_TSD | (insn[i] & 0x1F));
    }
}

static bool fill_locked(uint64_t address);

// A page can be filled by another thread between this one's fault and our look at
// it. Then the access only has to be repeated. A real fault, such as a write to
// read-only data, comes straight back at the same address: that one is let through.
static bool worth_a_retry(uint64_t address) {
    static _Thread_local uint64_t t_address, t_when;
    static _Thread_local int t_times;
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (address != t_address || now - t_when > 20000000) t_times = 0; // 20 ms
    t_address = address;
    t_when = now;
    return ++t_times <= 3;
}

bool cache_fill(uint64_t address) {
    int i = copy_of(address);
    if (i < 0) return false;
    size_t index = (size_t)((address - COPY_BASE(i)) / g_page);
    pthread_mutex_lock(&g_lock);
    bool result = g_copies[i].state[index] ? worth_a_retry(address) : fill_locked(address);
    pthread_mutex_unlock(&g_lock);
    return result;
}

static bool fill_locked(uint64_t address) {
    int i = copy_of(address);
    if (i < 0) return false;
    copy_t *c = &g_copies[i];
    uint64_t offset = (address - COPY_BASE(i)) & ~(uint64_t)(g_page - 1);
    if (c->state[offset / g_page]) return false;
    uint64_t unslid = g_low + offset;
    uint8_t *target = (uint8_t *)(COPY_BASE(i) + offset);

    if (g_dynamic_at && unslid >= g_dynamic_at && unslid - g_dynamic_at < g_dynamic_size) {
        if (mmap(target, g_page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) != target) {
            int error = errno;
            // What is in the way, if anything.
            vm_address_t at = (vm_address_t)target;
            vm_size_t size = 0;
            vm_region_basic_info_data_64_t info = { 0 };
            mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
            mach_port_t object = MACH_PORT_NULL;
            kern_return_t kr = vm_region_64(mach_task_self(), &at, &size, VM_REGION_BASIC_INFO_64,
                                            (vm_region_info_t)&info, &count, &object);
            ik_log("cache: no room for the config page at %p: %s; next region %d 0x%llx size 0x%llx prot %d/%d\n",
                   (void *)target, strerror(error), kr, (unsigned long long)at, (unsigned long long)size,
                   info.protection, info.max_protection);
            return false;
        }
        if (unslid == g_dynamic_at) write_dynamic_data(target);
        c->state[offset / g_page] = 1;
        return true;
    }
    const region *r = NULL;
    for (int n = 0; n < g_region_count && !r; n++)
        if (unslid >= g_regions[n].address && unslid - g_regions[n].address < g_regions[n].size) r = &g_regions[n];
    if (!r) return false;

    uint64_t within = unslid - r->address;
    bool code = r->prot & VM_PROT_EXECUTE;
    // Build the page elsewhere and move it into place in one step, so another
    // thread never sees it half filled.
    uint8_t *staging = mmap(NULL, g_page, code ? PROT_READ | PROT_EXEC : PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANON, -1, 0);
    if (staging == MAP_FAILED) return false;
    uint8_t *writable = staging;
    vm_address_t alias = 0;
    vm_prot_t cur = 0, max = 0;
    bool ok = true;
    if (code) {
        ok = vm_remap(mach_task_self(), &alias, g_page, 0, VM_FLAGS_ANYWHERE, mach_task_self(),
                      (vm_address_t)staging, FALSE, &cur, &max, VM_INHERIT_NONE) == KERN_SUCCESS &&
             mprotect((void *)alias, g_page, PROT_READ | PROT_WRITE) == 0;
        writable = (uint8_t *)alias;
    }
    ok = ok && read_at(r->fd, writable, g_page, r->file_offset + within);
    if (ok && code) patch_code((uint32_t *)writable);
    if (ok && r->slide) rebase_page(writable, r->slide, within / g_page, COPY_BASE(i) - g_low);
    if (alias) vm_deallocate(mach_task_self(), alias, g_page);
    if (ok) {
        if (code) sys_icache_invalidate(staging, g_page);
        vm_address_t at = (vm_address_t)target;
        ok = vm_remap(mach_task_self(), &at, g_page, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, mach_task_self(),
                      (vm_address_t)staging, FALSE, &cur, &max, VM_INHERIT_NONE) == KERN_SUCCESS;
    }
    munmap(staging, g_page);
    if (!ok) return false;
    if (code) {
        sys_icache_invalidate(target, g_page);
        c->code_filled++;
    } else {
        uint8_t wanted = c->wanted[offset / g_page];
        int prot = wanted ? wanted - 1 : (int)(r->prot & (PROT_READ | PROT_WRITE));
        if (prot != (PROT_READ | PROT_WRITE)) mprotect(target, g_page, prot);
    }
    c->state[offset / g_page] = 1;
    c->filled++;
    return true;
}

void cache_ensure(uint64_t address, size_t length) {
    if (!length || copy_of(address) < 0) return;
    for (uint64_t a = address & ~(uint64_t)(g_page - 1); a < address + length; a += g_page)
        cache_fill(a);
}

bool cache_protect(uint64_t address, uint64_t length, int prot) {
    int i = copy_of(address);
    if (i < 0 || length > g_span - (address - COPY_BASE(i))) return false;
    copy_t *c = &g_copies[i];
    uint64_t start = address & ~(uint64_t)(g_page - 1);
    // Untouched pages only remember the request: dyld protects whole segments,
    // and filling them for that would cost hundreds of megabytes.
    for (uint64_t a = start; a < address + length; a += g_page) {
        size_t index = (size_t)((a - COPY_BASE(i)) / g_page);
        uint64_t unslid = g_low + (a - COPY_BASE(i));
        bool code = false;
        for (int n = 0; n < g_region_count; n++)
            if (unslid >= g_regions[n].address && unslid - g_regions[n].address < g_regions[n].size)
                code = g_regions[n].prot & VM_PROT_EXECUTE;
        if (code) continue;
        c->wanted[index] = (uint8_t)((prot & (PROT_READ | PROT_WRITE)) + 1);
        if (c->state[index] && mprotect((void *)a, g_page, prot & (PROT_READ | PROT_WRITE)) != 0)
            ik_log("  cache mprotect failed: %s\n", strerror(errno));
    }
    return true;
}

void cache_report(int i) {
    ik_log("cache copy %d: %llu pages filled (%llu code)\n", i, (unsigned long long)g_copies[i].filled,
           (unsigned long long)g_copies[i].code_filled);
}
