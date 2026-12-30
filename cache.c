// SPDX-License-Identifier: GPL-3.0-or-later
#include "cache.h"
#include "ikernel.h"
#include "kernel_internal.h"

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
#define HDR_IMAGES_TEXT         136 // offset, count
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
// The libraries' code lies end to end, with a few empty bytes up to the next one's start.
// A `b` reaches 128 MB, so every thread pointer read has some of these within its reach.
typedef struct {
    uint64_t at;            // from the start of the cache
    uint32_t room, checked; // bytes; whether they were seen to be empty
} gap;
static gap *g_gaps;
static int g_gap_count, g_main_fd = -1;
#define GAP_MAX  4096u
#define JUMP_ROOM 16u          // a jump's 12 bytes, kept clear of page ends
#define REACH    (124ull << 20)

typedef struct {
    uint64_t site, stub; // from the start of the cache
    uint32_t reg;
} jump;

typedef struct {
    uint8_t *state;  // one byte per page, 1 = filled; NULL = copy not in use
    uint8_t *wanted; // protection the guest asked for, plus 1; 0 = none
    uint64_t filled, code_filled;
    uint64_t base;   // where it goes, chosen when the copy is made
    bool reserved;   // the whole span is ours, so nothing else can land in it
    uint16_t *taken; // bytes used of each gap
    jump *jumps;
    int jump_count, jump_room, traps;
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

uint64_t cache_reserved(void) {
    uint64_t all = 0;
    for (int i = 0; i < CACHE_COPIES; i++) all += g_copies[i].reserved ? g_span : 0;
    return all;
}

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
    if (main_file) { strlcpy(g_main_file, path, sizeof g_main_file); g_main_fd = fd; }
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

static const region *region_at(uint64_t unslid) {
    for (int n = 0; n < g_region_count; n++)
        if (unslid >= g_regions[n].address && unslid - g_regions[n].address < g_regions[n].size) return &g_regions[n];
    return NULL;
}

static int by_address(const void *a, const void *b) {
    const uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

// The main file lists where each library's code starts and how long it is.
static void find_gaps(void) {
    typedef struct { uint8_t uuid[16]; uint64_t address; uint32_t size, path; } text;
    typedef struct { uint64_t address, size; } span;
    uint64_t table[2]; // offset, count
    free(g_gaps);
    g_gaps = NULL;
    g_gap_count = 0;
    if (ik_tsd_slot() < 0 || g_main_fd < 0 || !read_at(g_main_fd, table, sizeof table, HDR_IMAGES_TEXT) ||
        !table[1] || table[1] > 20000) return;
    const size_t count = (size_t)table[1];
    text *texts = malloc(count * sizeof *texts);
    span *spans = malloc(count * sizeof *spans);
    g_gaps = malloc(count * sizeof *g_gaps);
    if (texts && spans && g_gaps && read_at(g_main_fd, texts, count * sizeof *texts, table[0])) {
        for (size_t i = 0; i < count; i++) spans[i] = (span){ texts[i].address, texts[i].size };
        qsort(spans, count, sizeof *spans, by_address);
        for (size_t i = 0; i < count; i++) {
            const region *r = region_at(spans[i].address);
            if (!r || !(r->prot & VM_PROT_EXECUTE)) continue;
            const uint64_t from = (spans[i].address + spans[i].size + JUMP_ROOM - 1) & ~(uint64_t)(JUMP_ROOM - 1);
            uint64_t to = r->address + r->size;
            if (i + 1 < count && spans[i + 1].address < to) to = spans[i + 1].address;
            if (to < from + JUMP_ROOM) continue;
            g_gaps[g_gap_count++] = (gap){ from - g_low, (uint32_t)(to - from < GAP_MAX ? to - from : GAP_MAX), 0 };
        }
    }
    free(texts);
    free(spans);
    ik_log("cache: %d gaps between %zu libraries\n", g_gap_count, count);
}

static bool gap_is_empty(gap *g) {
    static uint8_t bytes[GAP_MAX];
    if (g->checked) return g->room > 0;
    g->checked = 1;
    const region *r = region_at(g_low + g->at);
    bool empty = r && read_at(r->fd, bytes, g->room, r->file_offset + (g_low + g->at - r->address));
    for (uint32_t i = 0; empty && i < g->room; i++) empty = !bytes[i];
    if (!empty) g->room = 0;
    return empty;
}

// Room for one more jump, as near to `site` as there is. NULL: none within reach.
static const jump *new_jump(copy_t *c, uint64_t site, uint32_t reg) {
    if (!g_gap_count || !c->taken) return NULL;
    int high = 0;
    for (int size = g_gap_count; size > 0;) { // the first gap after `site`
        const int half = size / 2;
        if (g_gaps[high + half].at <= site) { high += half + 1; size -= half + 1; } else size = half;
    }
    int low = high - 1;
    while (low >= 0 || high < g_gap_count) {
        const uint64_t below = low >= 0 ? site - g_gaps[low].at : UINT64_MAX;
        const uint64_t above = high < g_gap_count ? g_gaps[high].at - site : UINT64_MAX;
        const int i = below < above ? low-- : high++;
        if ((below < above ? below : above) > REACH) return NULL;
        if (!gap_is_empty(&g_gaps[i]) || c->taken[i] + JUMP_ROOM > g_gaps[i].room) continue;
        if (c->jump_count == c->jump_room) {
            jump *more = realloc(c->jumps, (size_t)(c->jump_room + 512) * sizeof *more);
            if (!more) return NULL;
            c->jumps = more;
            c->jump_room += 512;
        }
        c->jumps[c->jump_count] = (jump){ site, g_gaps[i].at + c->taken[i], reg };
        c->taken[i] += JUMP_ROOM;
        return &c->jumps[c->jump_count++];
    }
    return NULL;
}

static void reserve_places(void);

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
    find_gaps();
    reserve_places();
    return true;
}

// The first span of addresses with nothing in it. The app's own memory lands
// somewhere else on every launch, so look each time.
static uint64_t free_span_in(uint64_t base, uint64_t to) {
    while (base + g_span <= to) {
        uint64_t end = 0;
        for (int i = 0; i < CACHE_COPIES; i++) // other copies may be mostly unmapped
            if ((g_copies[i].state || g_copies[i].reserved) && base < COPY_BASE(i) + g_span && COPY_BASE(i) < base + g_span)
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

// Most pages of a copy are never touched. Left empty, they are where the system puts new
// memory once the addresses below are used up, and a page of the library that is filled
// later then lands on top of somebody's stack or data. So the span is taken as a whole:
// it cannot be read or written and costs no memory.
static bool reserve(copy_t *c, bool again) {
    vm_address_t at = (vm_address_t)c->base;
    const kern_return_t kr = vm_map(mach_task_self(), &at, (vm_size_t)g_span, 0, again ? VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE : VM_FLAGS_FIXED,
                                    MEMORY_OBJECT_NULL, 0, FALSE, VM_PROT_NONE, VM_PROT_READ | VM_PROT_WRITE, VM_INHERIT_NONE);
    c->reserved = kr == KERN_SUCCESS;
    if (!c->reserved) ik_log("cache: the place at 0x%llx cannot be reserved: %d\n", (unsigned long long)c->base, kr);
    return c->reserved;
}

// All places at once, before the programs' memory has spread. With small addresses there
// is room for one only, which is taken when it is needed.
static void reserve_places(void) {
    int count = 0;
    if (!ik_large_addresses()) return;
    for (; count < CACHE_COPIES; count++) {
        copy_t *c = &g_copies[count];
        if (!c->reserved && (!(c->base = free_span()) || !reserve(c, false))) break;
    }
    ik_log("cache: %d places reserved, from 0x%llx to 0x%llx\n", count, (unsigned long long)g_copies[0].base,
           (unsigned long long)(count ? g_copies[count - 1].base + g_span : 0));
}

static bool copy_start(int i) {
    copy_t *c = &g_copies[i];
    if (!c->reserved) {
        if (!(c->base = free_span())) return false;
        reserve(c, false); // without it the copy works too, as long as nothing lands in it
    }
    c->filled = c->code_filled = 0;
    c->jump_count = c->jump_room = c->traps = 0;
    c->jumps = NULL;
    c->taken = calloc((size_t)g_gap_count + 1, sizeof *c->taken); // without it, traps have to do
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
    if (c->state && !(c->reserved && reserve(c, true))) // reserved anew, all its pages are gone
        for (uint64_t page = 0; page < g_span / g_page; page++)
            if (c->state[page]) munmap((void *)(COPY_BASE(i) + page * g_page), g_page);
    free(c->state);
    free(c->wanted);
    free(c->taken);
    free(c->jumps);
    c->state = c->wanted = NULL;
    c->taken = NULL;
    c->jumps = NULL;
    pthread_mutex_unlock(&g_lock);
}

void cache_close(void) {
    for (int i = 0; i < CACHE_COPIES; i++) {
        cache_drop(i);
        if (g_copies[i].reserved) munmap((void *)COPY_BASE(i), (size_t)g_span);
        g_copies[i].reserved = false;
    }
    for (int i = 0; i < g_region_count; i++) free(g_regions[i].slide);
    for (int i = 0; i < g_fd_count; i++) close(g_fds[i]);
    g_region_count = g_fd_count = 0;
    g_main_fd = -1;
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

static void patch_code(copy_t *c, uint32_t *insn, uint64_t offset) {
    for (size_t i = 0; i < g_page / 4; i++) {
        if (insn[i] == SVC_80) {
            insn[i] = BRK(CACHE_BRK_SVC);
        } else if ((insn[i] & ~0x1Fu) == MRS_TPIDRRO && (insn[i] & 0x1F) != 31) {
            const uint32_t reg = insn[i] & 0x1F;
            const jump *j = new_jump(c, offset + i * 4, reg);
            if (j) insn[i] = 0x14000000u | ((uint32_t)((int64_t)(j->stub - j->site) >> 2) & 0x03FFFFFFu);
            else { insn[i] = BRK(CACHE_BRK_TSD | reg); c->traps++; }
        }
    }
}

// Every jump that lies in the page at `offset`, into the page's bytes.
static void write_jumps(const copy_t *c, uint8_t *page, uint64_t offset) {
    for (int i = 0; i < c->jump_count; i++) {
        const jump *j = &c->jumps[i];
        if (j->stub - offset < g_page) ik_write_tsd_jump((uint32_t *)(page + (j->stub - offset)), j->reg, (int64_t)(j->site + 4 - j->stub));
    }
}

// A page is built elsewhere and moved into place in one step, so another thread never
// sees it half filled. Code can only be written through a second view of it.
typedef struct {
    uint8_t *staging, *writable;
    vm_address_t alias;
} draft;

static bool draft_begin(draft *d, bool code) {
    vm_prot_t cur = 0, max = 0;
    d->alias = 0;
    d->staging = mmap(NULL, g_page, code ? PROT_READ | PROT_EXEC : PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (d->staging == MAP_FAILED) return false;
    d->writable = d->staging;
    if (!code) return true;
    const bool ok = vm_remap(mach_task_self(), &d->alias, g_page, 0, VM_FLAGS_ANYWHERE, mach_task_self(),
                             (vm_address_t)d->staging, FALSE, &cur, &max, VM_INHERIT_NONE) == KERN_SUCCESS &&
                    mprotect((void *)d->alias, g_page, PROT_READ | PROT_WRITE) == 0;
    d->writable = (uint8_t *)d->alias;
    return ok;
}

// Always to be called after draft_begin, unless there was no memory at all.
// `ours`: there is a page of the copy in that place, or the place is reserved for one.
static bool draft_end(draft *d, uint8_t *target, bool code, bool ok, bool ours) {
    if (d->staging == MAP_FAILED) return false;
    vm_prot_t cur = 0, max = 0;
    if (d->alias) vm_deallocate(mach_task_self(), d->alias, g_page);
    if (ok) {
        if (code) sys_icache_invalidate(d->staging, g_page);
        vm_address_t at = (vm_address_t)target;
        const kern_return_t kr = vm_remap(mach_task_self(), &at, g_page, 0, ours ? VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE : VM_FLAGS_FIXED,
                                          mach_task_self(), (vm_address_t)d->staging, FALSE, &cur, &max, VM_INHERIT_NONE);
        ok = kr == KERN_SUCCESS;
        if (!ok) ik_log("cache: page %p cannot be put in place: %d%s\n", (void *)target, kr, ours ? "" : " (is something else there?)");
    }
    munmap(d->staging, g_page);
    if (ok && code) sys_icache_invalidate(target, g_page);
    return ok;
}

// New jumps, from number `first` on, whose page is in use already: it is replaced by one
// that has them. Reads whose jump could not be written get a trap after all.
static void add_jumps(int copy, int first, uint64_t offset, uint32_t *insn) {
    copy_t *c = &g_copies[copy];
    for (int i = first; i < c->jump_count; i++) {
        const uint64_t page = c->jumps[i].stub & ~(uint64_t)(g_page - 1);
        bool seen = page == offset || !c->state[page / g_page];
        for (int k = first; k < i && !seen; k++) seen = (c->jumps[k].stub & ~(uint64_t)(g_page - 1)) == page;
        if (seen) continue;
        draft d;
        uint8_t *target = (uint8_t *)(COPY_BASE(copy) + page);
        const bool ok = draft_begin(&d, true);
        if (ok) {
            memcpy(d.writable, target, g_page);
            write_jumps(c, d.writable, page);
        }
        if (draft_end(&d, target, true, ok, true)) continue;
        for (int k = first; k < c->jump_count; k++) {
            if ((c->jumps[k].stub & ~(uint64_t)(g_page - 1)) != page) continue;
            insn[(c->jumps[k].site - offset) / 4] = BRK(CACHE_BRK_TSD | c->jumps[k].reg);
            c->traps++;
        }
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
    const region *r = region_at(unslid);
    if (!r) return false;

    uint64_t within = unslid - r->address;
    bool code = r->prot & VM_PROT_EXECUTE;
    draft d;
    const bool ok = draft_begin(&d, code) && read_at(r->fd, d.writable, g_page, r->file_offset + within);
    if (ok && code) {
        const int first = c->jump_count;
        patch_code(c, (uint32_t *)d.writable, offset);
        write_jumps(c, d.writable, offset); // others' and its own
        add_jumps(i, first, offset, (uint32_t *)d.writable);
    }
    if (ok && r->slide) rebase_page(d.writable, r->slide, within / g_page, COPY_BASE(i) - g_low);
    if (!draft_end(&d, target, code, ok, c->reserved)) return false;
    if (code) {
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
    ik_log("cache copy %d: %llu pages filled (%llu code), %s, thread pointer reads: %d jumps, %d traps\n", i,
           (unsigned long long)g_copies[i].filled, (unsigned long long)g_copies[i].code_filled,
           g_copies[i].reserved ? "reserved" : "NOT reserved", g_copies[i].jump_count, g_copies[i].traps);
}
