// Milestone 6, first step: where can the guest's shared cache come from?
//   1. the cache files on this system, if the sandbox lets us read them
//   2. the copy already mapped into this process
// and whether the two agree on code pages.
#include "ikernel.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

extern const void *_dyld_get_shared_cache_range(size_t *length);

#define MB (1ull << 20)

static const char *const k_dirs[] = {
    "/System/Cryptexes/OS/System/Library/Caches/com.apple.dyld",
    "/System/Library/Caches/com.apple.dyld",
    "/System/Cryptexes/OS/System/Library/dyld",
    "/System/Library/dyld",
    "/private/preboot/Cryptexes/OS/System/Library/Caches/com.apple.dyld",
};

// Fields of the cache header and mapping table used here.
typedef struct { uint64_t address, size, file_offset; uint32_t max_prot, init_prot; } mapping_t;

static bool read_at(int fd, void *to, size_t len, off_t at) { return pread(fd, to, len, at) == (ssize_t)len; }

// Compares the first code page of the file with the same page in memory.
static void compare_code(int fd, const uint8_t *host) {
    uint32_t table[2]; // mappingOffset, mappingCount at header offset 0x10
    mapping_t first;
    if (!read_at(fd, table, sizeof table, 0x10) || !table[1] || !read_at(fd, &first, sizeof first, table[0])) {
        ik_log("  could not read the mapping table\n");
        return;
    }
    ik_log("  first mapping 0x%llx, %llu MB, prot %u\n", (unsigned long long)first.address,
           (unsigned long long)(first.size / MB), first.init_prot);

    size_t page = (size_t)getpagesize();
    if (first.size < 4 * page) return;
    // Skip the header pages; compare a page further into the code.
    uint64_t skip = (first.size / 2) & ~(uint64_t)(page - 1);
    static uint8_t from_file[1u << 14];
    size_t len = page < sizeof from_file ? page : sizeof from_file;
    if (read_at(fd, from_file, len, (off_t)(first.file_offset + skip)))
        ik_log("  code page in memory %s the file\n", memcmp(from_file, host + skip, len) ? "DIFFERS from" : "matches");

    void *map = mmap(NULL, page, PROT_READ, MAP_PRIVATE, fd, (off_t)first.file_offset);
    ik_log("  mapping the file read-only: %s\n", map == MAP_FAILED ? strerror(errno) : "ok");
    if (map != MAP_FAILED) munmap(map, page);
}

static bool check_dir(const char *dir, const uint8_t *host) {
    DIR *d = opendir(dir);
    int list_error = d ? 0 : errno;
    int files = 0, readable = 0;
    unsigned long long bytes = 0;
    char path[1024], main_path[1024] = { 0 };
    struct dirent *entry;
    while (d && (entry = readdir(d))) {
        if (strncmp(entry->d_name, "dyld_shared_cache_arm64", 23) != 0) continue;
        snprintf(path, sizeof path, "%s/%s", dir, entry->d_name);
        files++;
        struct stat st;
        int fd = open(path, O_RDONLY);
        if (fd < 0) continue;
        if (fstat(fd, &st) == 0) { readable++; bytes += (unsigned long long)st.st_size; }
        close(fd);
        if (!strchr(entry->d_name, '.') && (!main_path[0] || strstr(entry->d_name, "arm64e")))
            strlcpy(main_path, path, sizeof main_path);
    }
    if (d) closedir(d);

    ik_log("%s\n", dir);
    if (list_error) ik_log("  cannot list: %s\n", strerror(list_error));
    else ik_log("  %d cache files, %d openable, %llu MB\n", files, readable, bytes / MB);

    // Listing and opening can be allowed separately, so try the known name too.
    if (!main_path[0]) snprintf(main_path, sizeof main_path, "%s/dyld_shared_cache_arm64e", dir);
    int fd = open(main_path, O_RDONLY);
    if (fd < 0) { ik_log("  open main file: %s\n", strerror(errno)); return false; }
    char magic[16] = { 0 };
    bool ok = read_at(fd, magic, sizeof magic - 1, 0) && strncmp(magic, "dyld_v1", 7) == 0;
    ik_log("  main file magic: %s\n", ok ? magic : "not readable");
    if (ok && host) compare_code(fd, host);
    close(fd);
    return ok;
}

bool ik_probe(char *log, size_t log_size) {
    ik_begin_log(log, log_size);

    size_t len = 0;
    const uint8_t *host = _dyld_get_shared_cache_range(&len);
    bool memory_ok = host && strncmp((const char *)host, "dyld_v1", 7) == 0;
    ik_log("mapped cache: %p, %llu MB, header %s\n", (const void *)host,
           (unsigned long long)(len / MB), memory_ok ? "readable" : "not found");

    bool found = false;
    for (size_t i = 0; i < sizeof k_dirs / sizeof k_dirs[0]; i++)
        found |= check_dir(k_dirs[i], memory_ok ? host : NULL);
    ik_log("cache files: %s\n", found ? "READABLE" : "not readable");
    return found || memory_ok;
}
