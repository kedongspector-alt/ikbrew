// SPDX-License-Identifier: GPL-3.0-or-later
// Milestone 12 probe: which of iOS's own programs could we try to run? Looks
// for launchd, its service descriptions and a few small system programs.
#include "ikernel.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <libkern/OSByteOrder.h>
#include <mach-o/fat.h>
#include <mach-o/loader.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

// Says whether a program can be read, and what kind of Mach-O it is.
static bool check_program(const char *path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) { ik_log("%s: %s\n", path, strerror(errno)); return false; }
    static uint8_t buffer[1u << 15];
    off_t start = 0;
    ssize_t n = pread(fd, buffer, sizeof buffer, 0);
    if (n >= (ssize_t)sizeof(struct fat_header) && OSSwapBigToHostInt32(*(uint32_t *)buffer) == FAT_MAGIC) {
        const struct fat_arch *arch = (const void *)(buffer + sizeof(struct fat_header));
        uint32_t count = OSSwapBigToHostInt32(((struct fat_header *)buffer)->nfat_arch);
        if (count && count < 16) start = OSSwapBigToHostInt32(arch[count - 1].offset);
        n = pread(fd, buffer, sizeof buffer, start);
    }
    close(fd);
    struct mach_header_64 h;
    if (n < (ssize_t)sizeof h) { ik_log("%s: opened, but unreadable\n", path); return false; }
    memcpy(&h, buffer, sizeof h);
    if (h.magic != MH_MAGIC_64) { ik_log("%s: readable, not a 64 bit program\n", path); return false; }
    int libraries = 0;
    size_t at = sizeof h;
    for (uint32_t i = 0; i < h.ncmds && at + sizeof(struct load_command) <= (size_t)n; i++) {
        struct load_command command;
        memcpy(&command, buffer + at, sizeof command);
        if (command.cmd == LC_LOAD_DYLIB) libraries++;
        if (command.cmdsize < sizeof command) break;
        at += command.cmdsize;
    }
    ik_log("%s: READABLE, %s, links %d libraries\n", path,
           (h.cpusubtype & 0xFF) == 2 ? "arm64e" : "arm64", libraries);
    return true;
}

static void list(const char *dir) {
    DIR *d = opendir(dir);
    if (!d) { ik_log("%s: cannot list: %s\n", dir, strerror(errno)); return; }
    int entries = 0;
    struct dirent *e;
    char first[3][64] = { { 0 } };
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        if (entries < 3) strlcpy(first[entries], e->d_name, sizeof first[0]);
        entries++;
    }
    closedir(d);
    ik_log("%s: %d entries %s %s %s\n", dir, entries, first[0], first[1], first[2]);
}

bool ik_probe(char *log, size_t log_size) {
    ik_begin_log(log, log_size);
    bool launchd = check_program("/sbin/launchd");
    list("/System/Library/LaunchDaemons");
    const char *programs[] = { "/usr/libexec/xpcproxy", "/usr/libexec/logd", "/usr/sbin/cfprefsd",
                               "/usr/sbin/notifyd", "/usr/bin/powerlog", "/usr/libexec/amfid" };
    int readable = 0;
    for (size_t i = 0; i < sizeof programs / sizeof programs[0]; i++) readable += check_program(programs[i]);
    list("/usr/libexec");
    ik_log("launchd: %s, other system programs readable: %d of 6\n", launchd ? "READABLE" : "not readable", readable);
    return true;
}
