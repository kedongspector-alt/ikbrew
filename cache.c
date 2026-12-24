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
static uint8_t *g_base, *g_state; // state: one byte per page, 1 = filled
static uint8_t *g_wanted;         // protection the guest asked for, plus 1; 0 = none
static uint64_t g_low, g_span, g_filled, g_code_filled;
static size_t g_page;
static pthread_mutex_t g_lock = PTHREAD_RECURSIVE_MUTEX_INITIALIZER;
static char g_main_file[1024];

const char *cache_path(void) { return g_main_file; }

uint8_t *cache_base(void) { return g_base; }
size_t cache_span(void) { return g_base ? (size_t)g_span : 0; }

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

bool cache_map(void) {
    g_page = (size_t)getpagesize();
    g_filled = g_code_filled = 0;
    uint64_t dynamic_at = 0, dynamic_size = 0;
    if (g_page > PAGE_MAX ||
        (!scan("/System/Cryptexes/OS/System/Library/Caches/com.apple.dyld", &dynamic_at, &dynamic_size) &&
         !scan("/System/Cryptexes/OS/System/Library/dyld", &dynamic_at, &dynamic_size))) {
        ik_log("cache: could not read the cache files\n");
        cache_unmap();
        return false;
    }

    g_low = UINT64_MAX;
    uint64_t high = 0;
    for (int i = 0; i < g_region_count; i++) {
        region *r = &g_regions[i];
        if (r->address < g_low) g_low = r->address;
        if (r->address + r->size > high) high = r->address + r->size;
        if (r->address % g_page || r->file_offset % g_page) { ik_log("cache: unaligned mapping\n"); cache_unmap(); return false; }
    }
    if (dynamic_at && dynamic_at + dynamic_size > high) high = dynamic_at + dynamic_size;
    g_span = high - g_low;

    void *base = mmap(NULL, (size_t)g_span, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    g_state = calloc((size_t)(g_span / g_page) + 1, 1);
    g_wanted = calloc((size_t)(g_span / g_page) + 1, 1);
    if (base == MAP_FAILED || !g_state || !g_wanted) {
        ik_log("cache: cannot reserve %llu MB: %s\n", (unsigned long long)(g_span >> 20), strerror(errno));
        cache_unmap();
        return false;
    }
    g_base = base;

    // Data with no pointers to adjust can stay file backed, which costs nothing.
    int direct = 0;
    for (int i = 0; i < g_region_count; i++) {
        region *r = &g_regions[i];
        if ((r->prot & VM_PROT_EXECUTE) || r->slide) continue;
        uint8_t *at = g_base + (r->address - g_low);
        if (mmap(at, (size_t)r->size, (int)(r->prot & (PROT_READ | PROT_WRITE)), MAP_PRIVATE | MAP_FIXED,
                 r->fd, (off_t)r->file_offset) == at) {
            memset(g_state + (r->address - g_low) / g_page, 1, (size_t)(r->size / g_page));
            direct++;
        }
    }
    // The kernel normally writes a small "dynamic data" block after the cache.
    // dyld requires it. Layout (DyldSharedCache::DynamicRegion): 16 byte magic,
    // then the id of the cache file, which dyld turns back into a path with
    // fsgetpath. We answer that call, so any non-zero id will do.
    if (dynamic_at) {
        uint8_t *at = g_base + (dynamic_at - g_low);
        size_t size = ((size_t)dynamic_size + g_page - 1) & ~(g_page - 1);
        if ((uint64_t)(at - g_base) + size <= g_span &&
            mmap(at, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) == at)
        {
            static const uint64_t file_id[2] = { 1, 1 };
            memcpy(at, "dyld_data    v3", 16);
            memcpy(at + 16, file_id, sizeof file_id);
            // Offsets of two strings stored after the 80 byte structure: the OS
            // cryptex and the cache file. dyld does not expect either to be absent.
            static const uint32_t where[2] = { 80, 112 };
            memcpy(at + 32, where, sizeof where);
            strlcpy((char *)at + where[0], "/System/Cryptexes/OS", where[1] - where[0]);
            strlcpy((char *)at + where[1], g_main_file, size - where[1]);
            memset(g_state + (at - g_base) / g_page, 1, size / g_page);
        }
    }
    ik_log("cache: %d files, %d mappings (%d file backed), %llu MB at %p (moved by 0x%llx)\n",
           g_fd_count, g_region_count, direct, (unsigned long long)(g_span >> 20), g_base,
           (unsigned long long)((uint64_t)g_base - g_low));
    return true;
}

void cache_unmap(void) {
    if (g_base) munmap(g_base, (size_t)g_span);
    for (int i = 0; i < g_region_count; i++) free(g_regions[i].slide);
    for (int i = 0; i < g_fd_count; i++) close(g_fds[i]);
    free(g_state);
    free(g_wanted);
    g_base = g_state = g_wanted = NULL;
    g_region_count = g_fd_count = 0;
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

bool cache_fill(uint64_t address) {
    if (!g_base || address < (uint64_t)g_base || address - (uint64_t)g_base >= g_span) return false;
    size_t index = (size_t)((address - (uint64_t)g_base) / g_page);
    bool untouched = !g_state[index];
    pthread_mutex_lock(&g_lock);
    // If another thread filled it while we waited, just retry the access.
    bool result = g_state[index] ? untouched : fill_locked(address);
    pthread_mutex_unlock(&g_lock);
    return result;
}

static bool fill_locked(uint64_t address) {
    if (!g_base || address < (uint64_t)g_base || address - (uint64_t)g_base >= g_span) return false;
    uint64_t offset = (address - (uint64_t)g_base) & ~(uint64_t)(g_page - 1);
    if (g_state[offset / g_page]) return false;
    uint64_t unslid = g_low + offset;
    const region *r = NULL;
    for (int i = 0; i < g_region_count && !r; i++)
        if (unslid >= g_regions[i].address && unslid - g_regions[i].address < g_regions[i].size) r = &g_regions[i];
    if (!r) return false;

    uint8_t *target = g_base + offset;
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
    if (ok && r->slide) rebase_page(writable, r->slide, within / g_page, (uint64_t)g_base - g_low);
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
        g_code_filled++;
    } else {
        uint8_t wanted = g_wanted[offset / g_page];
        int prot = wanted ? wanted - 1 : (int)(r->prot & (PROT_READ | PROT_WRITE));
        if (prot != (PROT_READ | PROT_WRITE)) mprotect(target, g_page, prot);
    }
    g_state[offset / g_page] = 1;
    g_filled++;
    return true;
}

void cache_ensure(uint64_t address, size_t length) {
    if (!g_base || !length) return;
    for (uint64_t a = address & ~(uint64_t)(g_page - 1); a < address + length; a += g_page)
        cache_fill(a);
}

bool cache_protect(uint64_t address, uint64_t length, int prot) {
    if (!g_base || address < (uint64_t)g_base || address - (uint64_t)g_base >= g_span ||
        length > g_span - (address - (uint64_t)g_base))
        return false;
    uint64_t start = address & ~(uint64_t)(g_page - 1);
    // Untouched pages only remember the request: dyld protects whole segments,
    // and filling them for that would cost hundreds of megabytes.
    for (uint64_t a = start; a < address + length; a += g_page) {
        size_t index = (size_t)(a - (uint64_t)g_base) / g_page;
        uint64_t unslid = g_low + (a - (uint64_t)g_base);
        bool code = false;
        for (int i = 0; i < g_region_count; i++)
            if (unslid >= g_regions[i].address && unslid - g_regions[i].address < g_regions[i].size)
                code = g_regions[i].prot & VM_PROT_EXECUTE;
        if (code) continue;
        g_wanted[index] = (uint8_t)((prot & (PROT_READ | PROT_WRITE)) + 1);
        if (g_state[index] && mprotect((void *)a, g_page, prot & (PROT_READ | PROT_WRITE)) != 0)
            ik_log("  cache mprotect failed: %s\n", strerror(errno));
    }
    return true;
}

void cache_report(void) {
    if (g_base)
        ik_log("cache: %llu pages filled (%llu code)\n", (unsigned long long)g_filled,
               (unsigned long long)g_code_filled);
}
