// SPDX-License-Identifier: GPL-3.0-or-later
// Runs a real dyld as the guest and records what it asks the kernel for. Only
// enough calls are answered to keep it moving; the rest return an error and
// show up in the log as the to-do list.
#include "cache.h"
#include "display.h"
#include "ikernel.h"
#include "iokit.h"
#include "kernel_internal.h"
#include "loader.h"
#include "remote.h"
#include "service.h"
#include "shared.h"

#include <CoreFoundation/CoreFoundation.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <mach-o/dyld.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <dispatch/dispatch.h>
#include <poll.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <mach/exception_types.h>
#include <mach/thread_status.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/param.h>
#include <sys/resource.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/clonefile.h>
#include <sys/ucontext.h>
#include <sys/xattr.h>
#include <time.h>
#include <unistd.h>
#include <uuid/uuid.h>

#define STACK_BYTES (8u << 20)
#define MAX_CALLS   60000  // of a test program; for services, how many are logged
#define FILE_CALLS  4000   // calls of a service after which its file calls are not logged
#define PLATFORM    0x80000000u
_Static_assert(IK_CALL_INPUT < IK_CALL_REGISTER && IK_CALL_LOOKUP < IK_CALL_SHOW, "calls of our own have different numbers");

extern int csops(pid_t pid, unsigned int ops, void *useraddr, size_t usersize);

// Guest pointers are untrusted: a bad one is an error here instead of a crash.
static bool copy_in(void *to, uint64_t from, size_t len) {
    cache_ensure(from, len);
    return ik_try_copy(to, (const void *)from, len);
}

static bool copy_out(uint64_t to, const void *from, size_t len) {
    cache_ensure(to, len);
    return ik_try_copy((void *)to, from, len);
}

bool ik_copy_in(void *to, uint64_t from, size_t size) { return copy_in(to, from, size); }
bool ik_copy_out(uint64_t to, const void *from, size_t size) { return copy_out(to, from, size); }

static void done(ik_frame *f, uint64_t value) { f->x[0] = value; f->nzcv &= ~IK_CARRY; }
static void fail(ik_frame *f, int err)       { f->x[0] = (uint64_t)err; f->nzcv |= IK_CARRY; }

#define GUEST_EXEC "/private/var/containers/hello"
#define MAX_FDS    256
#define MAX_PROCS CACHE_COPIES
#define MAX_ARGS  8
#define UNIX_CALLS 560
#define CALL_KINDS (UNIX_CALLS + 128)

// Everything one guest process owns. The macros let the code below read as if
// there were one process: each thread works on its own, `P`.
typedef struct process {
    ik_image dyld, main;
    char main_path[1024];
    char exec_path[256];      // where the guest believes its program is
    pthread_t main_thread;
    bool main_left;           // main thread ended but the process goes on
    int copy;                 // which shared cache copy
    uint64_t stack_top;
    int fds[MAX_FDS], fd_count;
    char fd_paths[MAX_FDS][256];
    bool fd_inherited[MAX_FDS];
    struct { vm_address_t at; vm_size_t size; } owned[4096];
    int owned_count;
    uint64_t thread_start, wq_start, pthread_size;
    uint32_t tsd_offset, port_offset, wq_qos;
    pthread_mutex_t wq_lock;
    pthread_cond_t wq_wake;
    int wq_wanted, wq_threads, wq_idle;
    bool wq_stop;
    struct event_queue *events; // guarded by wq_lock
    // Set up by whoever launches the process.
    int number, argc;
    _Atomic int calls;
    int said; // lines for a terminal
    char args[MAX_ARGS][128];
    char env[2][160];
    uint8_t *stack;
    void *tsd;
    int exit_code;
    bool finished, exit_called;
    bool first_process; // launchd: process 1, running as root
    bool managed;       // lives under the real launchd (which is itself included)
    bool sees_system;   // may read iOS's own files, as far as the app's sandbox does
    int troubles;       // failed calls that are in the log for that alone
    int pid;            // its number there
    uint32_t persona, persona_type; // the identity launchd gave it, or the kind it wanted for it
    uint32_t uid;       // and the user it runs as (the group has the same number)
    mach_port_t bootstrap; // the port it finds launchd by
    char label[128];       // what launchd calls it
    bool for_system, for_user; // the domains of launchd it belongs to
    bool boot_task;       // runs beside launchd's start; launchd takes it as already done
    bool shell;           // SpringBoard: launchd starts it itself, with an environment
    char more_env[12][160];
    // What its calls cost since that was last told: Unix calls by number, Mach traps after them.
    _Atomic uint32_t times[CALL_KINDS];
    _Atomic uint64_t spent[CALL_KINDS];
    int refused_advice;   // how many failed madvise calls are in the log
} process;

// SpringBoard is only run when asked for: it takes the last place in Brew.
#define SHELL_LABEL "com.apple.SpringBoard"
static bool g_with_shell;
void ik_want_shell(bool wanted) { g_with_shell = wanted; }

static process *g_processes[MAX_PROCS];
static int g_process_count;

// Programs launchd must start but Brew has no use for, such as the disk check:
// each gets a number, never runs, and counts as having ended with success.
#define STAND_IN_FIRST 1000
#define STAND_IN_MAX   2000
// REAL: a guest process has this number. APP: runs, and never was xpcproxy. SHELL: both of these.
enum { ENDED, RUNNING, REAL, APP, SHELL };
static sh_state *S; // shared with the helpers
static ik_remote g_remote;
#define g_stand_ins      (S->stand_ins)
#define g_stand_in_state (S->stand_in_state)
#define g_stand_in_names (S->stand_in_names) // their code signing identity
#define g_checked_in     (S->checked_in)     // one of them reached launchd
_Static_assert(STAND_IN_MAX == SH_STAND_INS, "room for stand-ins");
static mach_port_t g_launchd_port; // where launchd takes requests for the whole system
static mach_port_t g_user_port;    // and for the user's domain, "user/501"
static bool is_stand_in(uint64_t pid) {
    return pid >= STAND_IN_FIRST && pid < STAND_IN_FIRST + (uint64_t)g_stand_ins;
}
static process *process_with(uint64_t pid) {
    for (int i = 0; i < g_process_count; i++)
        if (g_processes[i]->managed && (uint64_t)g_processes[i]->pid == pid) return g_processes[i];
    return NULL;
}
static bool is_boot_task(uint64_t pid) {
    const process *p = process_with(pid);
    return p && p->boot_task;
}
static uint32_t uid_of(uint64_t pid) {
    const sh_member *m = sh_member_with(S, (int)pid);
    return m ? m->uid : 0;
}

void ik_set_remote(const ik_remote *remote) { g_remote = *remote; }

static void join_family(void) {
    audit_token_t self = { { 0 } };
    mach_msg_type_number_t words = TASK_AUDIT_TOKEN_COUNT;
    sh_enter(S, getpid());
    if (task_info(mach_task_self(), TASK_AUDIT_TOKEN, (task_info_t)&self, &words) == KERN_SUCCESS)
        sh_set_token(S, getpid(), self.val);
}

// Whom the name of a task that this thread was last given stands for.
static _Thread_local struct { mach_port_t name; int pid; } t_named;

void *ik_shared(size_t *size) {
    if (!S) {
        void *at = mmap(NULL, sizeof *S, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
        if (at == MAP_FAILED) { ik_log("no memory for the shared state: %s\n", strerror(errno)); abort(); }
        S = at;
        join_family();
    }
    if (size) *size = sizeof *S;
    return S;
}

void ik_join(void *shared) {
    S = shared;
    join_family();
}
static _Thread_local process *P;
static pthread_mutex_t g_exit_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_exit_wake = PTHREAD_COND_INITIALIZER;

#define g_dyld (P->dyld)
#define g_main (P->main)
#define g_main_path (P->main_path)
#define g_stack_top (P->stack_top)
#define g_fds (P->fds)
#define g_fd_count (P->fd_count)
#define g_fd_paths (P->fd_paths)
#define g_owned (P->owned)
#define g_owned_count (P->owned_count)
#define g_thread_start (P->thread_start)
#define g_tsd_offset (P->tsd_offset)
#define g_port_offset (P->port_offset)
#define g_wq_start (P->wq_start)
#define g_pthread_size (P->pthread_size)
#define g_wq_lock (P->wq_lock)
#define g_wq_wake (P->wq_wake)
#define g_wq_wanted (P->wq_wanted)
#define g_wq_threads (P->wq_threads)
#define g_wq_idle (P->wq_idle)
#define g_wq_qos (P->wq_qos)
#define g_wq_stop (P->wq_stop)



// The only files the guest can reach, and the descriptors we opened for it.

// /data is the one folder the guest may change. It is a real folder of ours.
// The time zones are iOS's own: every app may read them, and clocks need the one in use.
static bool is_time_zone(const char *guest) {
    const char *at = strncmp(guest, "/private/", 9) == 0 ? guest + 8 : guest;
    return strncmp(at, "/var/db/timezone", 16) == 0 && (!at[16] || at[16] == '/') && !strstr(guest, "..");
}

static bool is_var(const char *guest) { // the /var of launchd and its programs, kept in /data/private
    return P->managed && !strstr(guest, "..") && !(P->sees_system && is_time_zone(guest)) &&
           (strncmp(guest, "/var/", 5) == 0 || strncmp(guest, "/private/var/", 13) == 0 ||
            strncmp(guest, "/private//var/", 14) == 0 || // as launchd writes one of them
            (P->sees_system && !P->first_process && strcmp(guest, "/private/var") == 0)); // the disk with the data
}

static bool is_data(const char *guest) {
    if (is_var(guest)) return true;
    return (strcmp(guest, "/data") == 0 || strncmp(guest, "/data/", 6) == 0) && !strstr(guest, "..");
}

// The one library Apple keeps outside the cache: Objective-C loads it to turn a
// block into a method. Its pages of code come from the file itself, signed.
#define TRAMPOLINES "/usr/lib/libobjc-trampolines.dylib"

// Where this iOS keeps that file. The app's own Objective-C needs it as well, so
// making one such method here brings it in, and dyld then knows its path.
static const char *trampolines_file(void) {
    static char found[512];
    if (found[0]) return found;
    void *(*make)(void *) = (void *(*)(void *))dlsym(RTLD_DEFAULT, "imp_implementationWithBlock");
    if (make) make((void *)^(void *me) { (void)me; });
    const char *places[4] = { NULL, TRAMPOLINES, "/System/Cryptexes/OS" TRAMPOLINES, "/private/preboot/Cryptexes/OS" TRAMPOLINES };
    for (uint32_t i = 0; i < _dyld_image_count() && !places[0]; i++) {
        const char *name = _dyld_get_image_name(i);
        if (name && strstr(name, "libobjc-trampolines")) places[0] = name;
    }
    ik_log("  the app's own copy: %s\n", places[0] ? places[0] : "not loaded");
    for (int i = 0; i < 4 && !found[0]; i++) {
        if (!places[i]) continue;
        int fd = open(places[i], O_RDONLY);
        ik_log("  %s: %s\n", places[i], fd < 0 ? strerror(errno) : "can be read");
        if (fd < 0) continue;
        close(fd);
        strlcpy(found, places[i], sizeof found);
    }
    if (!found[0]) strlcpy(found, TRAMPOLINES, sizeof found);
    return found;
}

static const char *host_path(const char *guest) {
    if (is_data(guest)) {
        static char data[2][1024]; // two, so rename can hold both names
        static int which;
        char *out = data[which ^= 1];
        strlcpy(out, g_main_path, sizeof data[0]);
        char *slash = strrchr(out, '/');
        if (slash) *slash = 0; else strlcpy(out, ".", sizeof data[0]);
        if (is_var(guest)) strlcat(out, strncmp(guest, "/var/", 5) == 0 ? "/data/private" : "/data", sizeof data[0]);
        strlcat(out, guest, sizeof data[0]);
        return out;
    }
    // The guest's root is an ordinary folder of ours (where the program lives).
    static char root[1024];
    if (strcmp(guest, "/") == 0) {
        strlcpy(root, g_main_path, sizeof root);
        char *slash = strrchr(root, '/');
        if (slash) *slash = 0; else strlcpy(root, ".", sizeof root);
        return root;
    }
    // The console is a sink too; writes are logged whatever the descriptor.
    if (strcmp(guest, "/dev/null") == 0 || strcmp(guest, "/dev/console") == 0) return "/dev/null";
    if (strcmp(guest, P->exec_path) == 0) return g_main_path;
    // Who the users are. Apps may not read iOS's list, so programs get a small one.
    const char *etc = strncmp(guest, "/private/etc/", 13) == 0 ? guest + 13 : strncmp(guest, "/etc/", 5) == 0 ? guest + 5 : "";
    if (P->managed && (strcmp(etc, "master.passwd") == 0 || strcmp(etc, "passwd") == 0 || strcmp(etc, "group") == 0)) {
        static char users[1024];
        strlcpy(users, g_main_path, sizeof users);
        char *slash = strrchr(users, '/');
        if (slash) *slash = 0; else strlcpy(users, ".", sizeof users);
        strlcat(users, "/data/etc-", sizeof users);
        strlcat(users, etc, sizeof users);
        return users;
    }
    // The folders programs live in. A program asks for its own to learn which app
    // or tool it is; it sees an empty folder, as iOS shows an app no more.
    static const char *const homes[] = { "/usr", "/usr/libexec", "/usr/sbin", "/usr/bin", "/sbin", "/bin" };
    for (size_t i = 0; P->managed && i < sizeof homes / sizeof homes[0]; i++) {
        size_t n = strlen(homes[i]);
        if (strncmp(guest, homes[i], n) != 0 || (guest[n] && strcmp(guest + n, "/") != 0)) continue;
        static char empty[1024];
        strlcpy(empty, g_main_path, sizeof empty);
        char *slash = strrchr(empty, '/');
        if (slash) *slash = 0; else strlcpy(empty, ".", sizeof empty);
        strlcat(empty, "/data/programs", sizeof empty);
        return empty;
    }
    // launchd reads its configuration, Metal its driver. These are iOS's own files,
    // opened only for reading and only as far as the app's sandbox allows.
    if (P->sees_system && !strstr(guest, "..") &&
        (strncmp(guest, "/System/Library/", 16) == 0 || strcmp(guest, "/System") == 0 || strcmp(guest, "/System/Library") == 0 ||
         strcmp(guest, "/Applications") == 0 || strncmp(guest, "/Applications/", 14) == 0 || strncmp(guest, "/etc/", 5) == 0 ||
         strncmp(guest, "/private/etc/", 13) == 0 || strncmp(guest, "/usr/share/", 11) == 0 || is_time_zone(guest)))
        return guest;
    if (strcmp(guest, TRAMPOLINES) == 0) return trampolines_file();
    // Other files of the cache set, which dyld may open for itself.
    size_t stem = strlen(cache_path());
    if (stem && strncmp(guest, cache_path(), stem) == 0 && !strstr(guest, "..")) return guest;
    return NULL;
}

// The other way round: what programs in here call the file that iOS calls `host`. `asked` is
// the name they used, `real` what that stood for; both NULL if they had no name for it.
// Without this, lsd notes down Brew's own folder as the disk that all apps are on. iOS gives
// that folder another name with every install, and inside Brew it means nothing at all, so
// from its saved list lsd did not find one app.
static void guest_name_of(const char *host, const char *asked, const char *real, char *out, size_t room) {
    const char *at = strncmp(host, "/private/var/", 13) == 0 ? host + 8 : host; // iOS writes both
    static char folder[1024]; // guests have small stacks, and g_syscall_lock is held
    if (asked && real && strcmp(strncmp(real, "/private/var/", 13) == 0 ? real + 8 : real, at) == 0) {
        snprintf(out, room, "%s%s", strncmp(asked, "/var/", 5) == 0 ? "/private" : "", asked);
        for (size_t n = strlen(out); n > 1 && out[n - 1] == '/'; n--) out[n - 1] = 0;
        return;
    }
    strlcpy(folder, strncmp(g_main_path, "/private/var/", 13) == 0 ? g_main_path + 8 : g_main_path, sizeof folder);
    char *slash = strrchr(folder, '/');
    if (slash) *slash = 0;
    const size_t n = strlen(folder);
    if (!slash || !n || strncmp(at, folder, n) != 0 || (at[n] && at[n] != '/')) { strlcpy(out, host, room); return; }
    at += n;
    if (P->managed && strncmp(at, "/data/private/var", 17) == 0 && (!at[17] || at[17] == '/')) at += 5;
    strlcpy(out, *at ? at : "/", room);
}

// Such names in the answer of getattrlist: each is at some distance from a pair of numbers
// that tell the distance and the length.
#define WANTS_FULL_PATH 0x08000000u // ATTR_CMN_FULLPATH
static void rename_details(uint8_t *details, size_t size, const char *asked, const char *real) {
    uint32_t total;
    if (size < sizeof total) return;
    memcpy(&total, details, sizeof total);
    for (uint32_t at = 4; total <= size && at + 8 <= total; at += 4) {
        int32_t away;
        uint32_t length;
        memcpy(&away, details + at, sizeof away);
        memcpy(&length, details + at + 4, sizeof length);
        if (away < 8 || (uint32_t)away >= total - at || length < 2 || length > total - at - (uint32_t)away) continue;
        char *name = (char *)details + at + away;
        static char ours[1024];
        if (name[0] != '/' || strnlen(name, length) != length - 1) continue;
        guest_name_of(name, asked, real, ours, sizeof ours);
        const uint32_t now = (uint32_t)strlen(ours) + 1;
        if (now > length) { // rare: ours are the shorter ones. Only the last can grow
            const uint32_t end = (uint32_t)(at + (uint32_t)away + now + 3) & ~3u;
            if (at + (uint32_t)away + ((length + 3) & ~3u) != total || end > size) continue;
            memcpy(details, &end, sizeof end);
            total = end;
        }
        memcpy(name, ours, now);
        memcpy(details + at + 4, &now, sizeof now);
    }
}

static const char *fd_path(uint64_t fd) {
    for (int i = 0; i < g_fd_count; i++)
        if ((uint64_t)g_fds[i] == fd) return g_fd_paths[i];
    return NULL;
}

static bool owns_fd(uint64_t fd) { return fd_path(fd) != NULL; }

static bool is_pipe(uint64_t fd) {
    const char *path = fd_path(fd);
    return path && strcmp(path, "pipe") == 0;
}

static void close_fds(void) {
    for (int i = 0; i < g_fd_count; i++)
        if (!P->fd_inherited[i]) close(g_fds[i]);
    g_fd_count = 0;
}

static void guest_open(ik_frame *f, const char *path, int flags, int mode) {
    ik_log("  path: %s\n", path);
    int fd;
    // What this iPhone is and has, as iOS wrote it down for all programs. Apps may read it as well.
    if (P->managed && !(flags & O_ACCMODE) && g_fd_count < MAX_FDS && strncmp(path, "/private/var/", 13) == 0 &&
        strstr(path, "/systemgroup.com.apple.mobilegestaltcache/Library/Caches/com.apple.MobileGestalt.plist")) {
        fd = open("/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache/Library/Caches/com.apple.MobileGestalt.plist", O_RDONLY);
        ik_log("  iOS's own: %s\n", fd < 0 ? strerror(errno) : "ok");
        if (fd >= 0) {
            strlcpy(g_fd_paths[g_fd_count], path, sizeof g_fd_paths[0]);
            P->fd_inherited[g_fd_count] = false;
            g_fds[g_fd_count++] = fd;
            done(f, (uint64_t)fd);
            return;
        }
    }
    if (g_remote.open_file && (is_data(path) || strncmp(path, "/etc/", 5) == 0) && g_fd_count < MAX_FDS) {
        fd = g_remote.open_file(path, flags & ~0x20000000, mode);
        if (fd < 0) { fail(f, -fd); return; }
        strlcpy(g_fd_paths[g_fd_count], path, sizeof g_fd_paths[0]);
        g_fds[g_fd_count++] = fd;
        done(f, (uint64_t)fd);
        return;
    }
    const char *real = host_path(path);
    if (!real || g_fd_count == MAX_FDS) { fail(f, ENOENT); return; }
    // 0x20000000 is O_NOFOLLOW_ANY; the way to our folder has links in it.
    if (is_data(path)) fd = open(real, flags & ~0x20000000, mode);
    else fd = open(real, strcmp(real, "/dev/null") == 0 ? O_RDWR : O_RDONLY);
    if (fd < 0) { fail(f, errno); return; }
    strlcpy(g_fd_paths[g_fd_count], path, sizeof g_fd_paths[0]);
    g_fds[g_fd_count++] = fd;
    done(f, (uint64_t)fd);
}

static void guest_stat(ik_frame *f, int result, const struct stat *st, uint64_t out) {
    if (result != 0) fail(f, errno);
    else if (!copy_out(out, st, sizeof *st)) fail(f, EFAULT);
    else done(f, 0);
}

static uint8_t g_bytes[1u << 16]; // on their way to or from a file; under the syscall lock

// From or to a file, `offset` below zero: where it stands. All of it, however much, as iOS
// does: programs take a short answer for the end of the file or a full disk. How much was
// moved, or an error below zero.
static int64_t read_file(uint64_t fd, uint64_t to, uint64_t len, int64_t offset) {
    uint64_t moved = 0;
    if (!owns_fd(fd)) return -EBADF;
    while (moved < len) {
        const size_t want = len - moved < sizeof g_bytes ? (size_t)(len - moved) : sizeof g_bytes;
        const ssize_t n = offset < 0 ? read((int)fd, g_bytes, want) : pread((int)fd, g_bytes, want, (off_t)(offset + (int64_t)moved));
        if (n < 0) return moved ? (int64_t)moved : -errno;
        if (n && !copy_out(to + moved, g_bytes, (size_t)n)) return -EFAULT;
        moved += (uint64_t)n;
        if ((size_t)n < want || is_pipe(fd)) break;
    }
    return (int64_t)moved;
}

static int64_t write_file(uint64_t fd, uint64_t from, uint64_t len, int64_t offset) {
    uint64_t moved = 0;
    if (!owns_fd(fd)) return -EBADF;
    while (moved < len) {
        const size_t want = len - moved < sizeof g_bytes ? (size_t)(len - moved) : sizeof g_bytes;
        if (!copy_in(g_bytes, from + moved, want)) return moved ? (int64_t)moved : -EFAULT;
        const ssize_t n = offset < 0 ? write((int)fd, g_bytes, want) : pwrite((int)fd, g_bytes, want, (off_t)(offset + (int64_t)moved));
        if (n < 0) return moved ? (int64_t)moved : -errno;
        moved += (uint64_t)n;
        if ((size_t)n < want) break;
    }
    return (int64_t)moved;
}

static void moved_or_failed(ik_frame *f, int64_t moved) {
    if (moved < 0) fail(f, (int)-moved); else done(f, (uint64_t)moved);
}

// pread, or read when `offset` is negative.
static void guest_read(ik_frame *f, uint64_t fd, uint64_t to, uint64_t len, int64_t offset) {
    moved_or_failed(f, read_file(fd, to, len, offset));
}
static int g_calls, g_quiet;

// iOS tells a program the full path of a file, which for one in its /var leads
// through Brew's own folder. Coming back from the program it is /var again.
// `bytes` is a copy. Text for a terminal goes to the log.
static void guest_write(ik_frame *f, uint64_t fd, const uint8_t *bytes, size_t len) {
    const int shown = (int)(len < 400 ? len : 400);
    if (!owns_fd(fd) || !(is_data(fd_path(fd)) || is_pipe(fd))) {
        const bool hushed = ik_hush(false); // what a program says is worth reading, up to a point
        if (++P->said > (P->shell ? 4000 : 200)) ik_hush(hushed);
        ik_log("  output[%d]: %.*s\n", P->number, (int)(len < 511 ? len : 511), (const char *)bytes);
        ik_hush(hushed);
        done(f, len);
        return;
    }
    if (strstr(fd_path(fd), "/launchd.log")) // what launchd thinks is going on
        ik_log("  launchd.log: %.*s\n", shown, (const char *)bytes);
    else if (strstr(fd_path(fd), "/var/logs/") || strstr(fd_path(fd), "/Library/Logs/")) { // and services
        const bool hushed = ik_hush(false);
        ik_log("  %s: %.*s\n", strrchr(fd_path(fd), '/') + 1, shown, (const char *)bytes);
        ik_hush(hushed);
    }
    ssize_t wrote = write((int)fd, bytes, len);
    if (wrote < 0) fail(f, errno); else done(f, (uint64_t)wrote);
}

// ---- Files by name. A helper's guests keep their data where only Brew may go, so there
// Brew is asked to do it. Names given here must not lie in guest_string's own buffer if
// there are two of them.
static bool is_brews(const char *path) { return is_data(path) || strncmp(path, "/etc/", 5) == 0; }

static int on_own_file(int what, const char *path, const char *other, uint32_t how, ik_file_answer *answer) {
    const bool two = what == IK_RENAME || what == IK_LINK || what == IK_CLONE;
    char real[1024], second[1024];
    const char *found = host_path(path);
    if (!found) return -ENOENT;
    strlcpy(real, found, sizeof real);
    if (two) {
        if (!(found = host_path(other))) return -ENOENT;
        strlcpy(second, found, sizeof second);
    }
    int result;
    switch (what) {
    case IK_STAT: result = stat(real, &answer->st); break;
    case IK_ACCESS: result = access(real, (int)how); break;
    case IK_MKDIR: result = mkdir(real, (mode_t)how); break;
    case IK_RMDIR: result = rmdir(real); break;
    case IK_UNLINK: result = unlink(real); break;
    case IK_RENAME: result = how ? renamex_np(real, second, how) : rename(real, second); break;
    case IK_LINK: result = link(real, second); break;
    case IK_CLONE: result = clonefile(real, second, how); break;
    case IK_SYMLINK: result = symlink(other, real); break;
    case IK_READLINK: result = answer->length = (int)readlink(real, answer->text, sizeof answer->text); break;
    default: return -EINVAL;
    }
    return result < 0 ? -errno : 0;
}

static int on_file(int what, const char *path, const char *other, uint32_t how, ik_file_answer *answer) {
    static ik_file_answer unused;
    if (!answer) answer = &unused;
    const bool brews = is_brews(path) || ((what == IK_LINK || what == IK_CLONE) && is_data(other));
    return g_remote.on_file && brews ? g_remote.on_file(what, path, other, how, answer)
                                     : on_own_file(what, path, other, how, answer);
}

// What cannot be asked for by name is asked of the file itself. A descriptor to close, or
// an error below zero; LENT_NONE if the name will do.
#define LENT_NONE (-100000)
static int lent_file(const char *path) {
    return g_remote.open_file && is_brews(path) ? g_remote.open_file(path, O_RDONLY, 0) : LENT_NONE;
}

static const char *without_our_folder(const char *path) {
    const char *home = g_main_path, *slash = strrchr(home, '/'), *at = path;
    if (!P->managed || !slash) return path;
    if (strncmp(home, "/private/", 9) == 0) home += 8;
    if (strncmp(at, "/private/", 9) == 0) at += 8;
    size_t n = (size_t)(slash - home);
    if (strncmp(at, home, n) != 0 || strncmp(at + n, "/data/private/var", 17) != 0) return path;
    return at + n + 5;
}

static const char *guest_string(uint64_t at) {
    static char s[512];
    size_t n = 0;
    while (n < sizeof s - 1) { // as much as is surely there: up to the end of the page
        const size_t page = 4096 - (size_t)((at + n) & 4095), room = sizeof s - 1 - n, part = page < room ? page : room;
        if (!copy_in(&s[n], at + n, part)) break;
        const char *end = memchr(&s[n], 0, part);
        if (end) { n = (size_t)(end - s); break; }
        n += part;
    }
    s[n] = 0;
    if (s[0] != '/') return s;
    // Two slashes are as good as one. (CoreEmoji asks for its folder as "//System/...".)
    n = 0;
    for (size_t i = 0; s[i]; i++) if (s[i] != '/' || s[i + 1] != '/') s[n++] = s[i];
    s[n] = 0;
    return without_our_folder(s);
}

static const char *name_of(int64_t num) {
    static const struct { int num; const char *name; } names[] = {
        { 1, "exit" }, { 7, "wait4" }, { 15, "chmod" }, { 16, "chown" }, { 30, "accept" }, { 37, "kill" },
        { 38, "crossarch_trap" }, { 46, "sigaction" }, { 54, "ioctl" }, { 55, "reboot" }, { 97, "socket" }, { 12, "chdir" }, { 50, "setlogin" }, { 147, "setsid" }, { 322, "iopolicysys" },
        { 98, "connect" }, { 104, "bind" }, { 106, "listen" }, { 136, "mkdir" }, { 167, "mount" }, { 195, "setrlimit" },
        { 244, "posix_spawn" }, { 344, "getdirentries64" }, { 345, "statfs64" }, { 347, "getfsstat64" },
        { 440, "memorystatus_control" }, { 441, "guarded_open_np" }, { 446, "proc_rlimit_control" },
        { 458, "coalition" }, { 459, "coalition_info" }, { 494, "persona" }, { 510, "coalition_ledger" },
        { 3, "read" }, { 4, "write" }, { 5, "open" }, { 6, "close" }, { 20, "getpid" },
        { 24, "getuid" }, { 25, "geteuid" }, { 33, "access" }, { 73, "munmap" }, { 74, "mprotect" }, { 90, "dup2" }, { 48, "sigprocmask" },
        { 92, "fcntl" }, { 95, "fsync" }, { 153, "pread" }, { 169, "csops" }, { 170, "csops_audittoken" },
        { 197, "mmap" }, { 199, "lseek" }, { 202, "sysctl" }, { 220, "getattrlist" },
        { 266, "shm_open" }, { 274, "sysctlbyname" }, { 294, "shared_region_check_np" },
        { 327, "issetugid" }, { 336, "proc_info" }, { 338, "stat64" }, { 339, "fstat64" },
        { 340, "lstat64" }, { 372, "thread_selfid" }, { 381, "mac_syscall" }, { 397, "write_nocancel" },
        { 398, "open_nocancel" }, { 399, "close_nocancel" }, { 427, "fsgetpath" }, { 438, "shared_region_map_and_slide_np" },
        { 463, "openat" }, { 483, "csrctl" }, { 500, "getentropy" }, { 515, "ulock_wait" },
        { 520, "terminate_with_payload" }, { 521, "abort_with_payload" }, { 536, "shared_region_map_and_slide_2_np" },
        { -10, "mach_vm_allocate" }, { -12, "mach_vm_deallocate" }, { -14, "mach_vm_protect" },
        { -15, "mach_vm_map" }, { -26, "mach_reply_port" }, { -27, "thread_self" }, { -28, "task_self" },
        { -29, "host_self" }, { -31, "mach_msg" }, { -47, "mach_msg2" },
    };
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++)
        if (names[i].num == num) return names[i].name;
    return "?";
}

// Copies a sysctl answer to the guest. `oldp` and `oldlenp` are guest pointers.
static void give_sysctl(ik_frame *f, const void *value, size_t len, uint64_t oldp, uint64_t oldlenp) {
    uint64_t room = 0, out = len;
    if (!oldlenp || !copy_in(&room, oldlenp, sizeof room)) { fail(f, EFAULT); return; }
    if (oldp && room < len) { fail(f, ENOMEM); return; }
    if ((oldp && len && !copy_out(oldp, value, len)) || !copy_out(oldlenp, &out, sizeof out)) fail(f, EFAULT);
    else done(f, 0);
}

static bool mib_is(const char *name, const int *mib, size_t count) {
    int want[CTL_MAXNAME];
    size_t n = CTL_MAXNAME;
    return sysctlnametomib(name, want, &n) == 0 && n == count && memcmp(want, mib, count * sizeof *mib) == 0;
}

// sysctl {0, 3} turns a name (passed as the "new value") into a mib. It is how
// sysctlbyname starts, and it changes nothing.
static void guest_name_to_mib(ik_frame *f, uint64_t namep, uint64_t namelen, uint64_t oldp, uint64_t oldlenp) {
    char name[128] = { 0 };
    int mib[CTL_MAXNAME];
    size_t n = CTL_MAXNAME;
    if (namelen >= sizeof name || !copy_in(name, namep, (size_t)namelen)) { fail(f, EINVAL); return; }
    ik_log("  name: %s\n", name);
    if (sysctlnametomib(name, mib, &n) != 0) { fail(f, errno); return; }
    give_sysctl(f, mib, n * sizeof mib[0], oldp, oldlenp);
}

// The name iOS files this device's memory limits under. Apps may not ask for it,
// but the file itself, com.apple.jetsamproperties.<name>.plist, can be seen.
static bool jetsam_product(char *name, size_t room) {
    static const char stem[] = "com.apple.jetsamproperties.";
    DIR *folder = opendir("/System/Library/LaunchDaemons");
    struct dirent *entry;
    bool found = false;
    while (folder && (entry = readdir(folder))) {
        const char *rest = entry->d_name + sizeof stem - 1, *end;
        if (strncmp(entry->d_name, stem, sizeof stem - 1) != 0 || !(end = strstr(rest, ".plist"))) continue;
        ik_log("  memory limits file: %s\n", entry->d_name);
        // NonUI is for devices without a screen; .darwin for iOS without its apps.
        if (found || strncmp(rest, "NonUI", 5) == 0 || strstr(rest, ".darwin") || (size_t)(end - rest) >= room) continue;
        memcpy(name, rest, (size_t)(end - rest));
        name[end - rest] = 0;
        found = true;
    }
    if (folder) closedir(folder);
    return found;
}

// Reads only, answered by the host kernel. Writes are refused.
static void guest_sysctl(ik_frame *f, int *mib, size_t count, const char *name,
                         uint64_t oldp, uint64_t oldlenp, uint64_t newp) {
    static uint8_t value[4096];
    size_t len = sizeof value;
    if (newp && P->first_process) { // launchd tunes the kernel; ours has nothing to tune
        ik_log("  sysctl write acknowledged, not made\n");
        if (oldlenp) give_sysctl(f, value, 0, 0, oldlenp); else done(f, 0);
        return;
    }
    // Not a change: the question which kind of program is meant comes as the "new value".
    // lsd asks it for every app and marks those as unfit for this device that it gets no
    // answer for.
    if (newp && (name ? strcmp(name, "kern.grade_cputype") == 0 : mib_is("kern.grade_cputype", mib, count))) {
        struct { uint32_t type, subtype; } program;
        int grade = 0;
        size_t room = sizeof grade;
        if (!copy_in(&program, newp, sizeof program)) { fail(f, EFAULT); return; }
        const bool told = sysctlbyname("kern.grade_cputype", &grade, &room, &program, sizeof program) == 0;
        if (!told) { // xnu's grade_binary for 64 bit devices: arm64e before v8 before any arm64
            const uint32_t kind = program.subtype & 0xffffff;
            grade = program.type == CPU_TYPE_ARM64 && kind <= 2 ? 10 + (int)kind : 0;
        }
        ik_log("  programs of kind 0x%x 0x%x: grade %d%s\n", program.type, program.subtype, grade, told ? "" : ", Brew's answer");
        give_sysctl(f, &grade, sizeof grade, oldp, oldlenp);
        return;
    }
    if (newp) { fail(f, EPERM); return; }
    // Apps may not ask which boot this is. containermanagerd crashes without an
    // answer; its boot is the one of the launchd in here, so it gets one of ours.
    if (P->managed && (name ? strcmp(name, "kern.bootsessionuuid") == 0 : mib_is("kern.bootsessionuuid", mib, count))) {
        static char boot[37];
        if (!boot[0]) {
            uuid_t id;
            uuid_generate_random(id);
            uuid_unparse_upper(id, boot);
        }
        ik_log("  this boot: %s\n", boot);
        give_sysctl(f, boot, sizeof boot, oldp, oldlenp);
        return;
    }
    // The guest's main stack is ours to give it. The host's answer would have
    // libpthread treat the app's own stack as the guest's.
    if (name ? strcmp(name, "kern.usrstack64") == 0 : mib_is("kern.usrstack64", mib, count)) {
        give_sysctl(f, &g_stack_top, sizeof g_stack_top, oldp, oldlenp);
        return;
    }
    // The network's lists (interfaces, routes) are often longer than `value`.
    if (!name && count && mib[0] == CTL_NET) {
        uint64_t room = 0;
        if (!oldlenp || !copy_in(&room, oldlenp, sizeof room)) { fail(f, EFAULT); return; }
        len = room < 1u << 20 ? (size_t)room : 1u << 20;
        void *list = oldp ? malloc(len ? len : 1) : NULL;
        if (oldp && !list) { fail(f, ENOMEM); return; }
        if (sysctl(mib, (u_int)count, list, &len, NULL, 0) != 0) {
            int error = errno;
            ik_log("  host refused: %d\n", error);
            fail(f, error);
        } else if (oldp) give_sysctl(f, list, len, oldp, oldlenp);
        else if (copy_out(oldlenp, &len, sizeof len)) done(f, 0); // only its length was asked for
        else fail(f, EFAULT);
        free(list);
        return;
    }
    int result = name ? sysctlbyname(name, value, &len, NULL, 0)
                      : sysctl(mib, (u_int)count, value, &len, NULL, 0);
    if (result != 0) {
        int error = errno;
        bool bootargs = name ? strcmp(name, "kern.bootargs") == 0 : mib_is("kern.bootargs", mib, count);
        // The guest has no ignition blob. Its libignition accepts "no such entry"
        // and halts on any other error.
        bool blob = name ? strcmp(name, "security.mac.img4.ignition_blob") == 0
                         : mib_is("security.mac.img4.ignition_blob", mib, count);
        if (blob) { fail(f, ENOENT); return; }
        // Exclaves, a separate world beside the kernel: usermanagerd restarts the
        // device over a refusal, and takes 255 for "this device has none".
        if (P->managed && (name ? strcmp(name, "kern.exclaves_status") == 0 : mib_is("kern.exclaves_status", mib, count))) {
            const int none = 255;
            give_sysctl(f, &none, sizeof none, oldp, oldlenp);
            return;
        }
        if (P->first_process && (name ? strcmp(name, "kern.minimalboot") == 0 : mib_is("kern.minimalboot", mib, count))) {
            const int no = 0;
            give_sysctl(f, &no, sizeof no, oldp, oldlenp);
            return;
        }
        if (P->first_process && (name ? strcmp(name, "hw.jetsam_properties_product_type") == 0
                                      : mib_is("hw.jetsam_properties_product_type", mib, count))) {
            char product[64] = { 0 };
            if (!jetsam_product(product, sizeof product)) { ik_log("  no memory limits file\n"); fail(f, error); return; }
            ik_log("  this device: %s\n", product);
            give_sysctl(f, product, strlen(product) + 1, oldp, oldlenp);
            return;
        }
        if (P->first_process && (name ? strcmp(name, "hw.osenvironment") == 0 : mib_is("hw.osenvironment", mib, count)))
            bootargs = true; // also an empty string
        if (!bootargs) { ik_log("  host refused: %d\n", error); fail(f, error); return; }
        value[0] = 0; // the guest has no boot arguments
        len = 1;
    }
    give_sysctl(f, value, len, oldp, oldlenp);
}

// dyld checks the disk for a replacement of every library in the cache, and
// protects memory constantly. Both are counted instead of logged.
// Protection matters for the cache's data, and for memory a program reserved without
// access to open it later. Apple's guard malloc does so for each block it hands out, and
// iOS turns that on in a few programs at random. Closing memory again is not followed.
static void guest_protect(uint64_t at, uint64_t size, int prot) {
    const int open = VM_PROT_READ | VM_PROT_WRITE;
    if (cache_protect(at, size, prot) || (prot & (open | VM_PROT_EXECUTE)) != open) return;
    vm_address_t found = (vm_address_t)at;
    vm_size_t length = 0;
    vm_region_basic_info_data_64_t info;
    mach_msg_type_number_t words = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t object = MACH_PORT_NULL;
    if (vm_region_64(mach_task_self(), &found, &length, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info,
                     &words, &object) != KERN_SUCCESS || found > at || info.protection != VM_PROT_NONE) return;
    kern_return_t kr = vm_protect(mach_task_self(), (vm_address_t)at, (vm_size_t)size, FALSE, open);
    if (kr != KERN_SUCCESS) ik_log("  could not open 0x%llx for the program: %d\n", (unsigned long long)at, kr);
}

static bool routine(ik_frame *f) {
    int32_t num = (int32_t)f->x[16];
    if (num == -14) {
        if (!f->x[3]) guest_protect(f->x[1], f->x[2], (int)f->x[4]);
        f->x[0] = KERN_SUCCESS;
    } else if (num == 75) { // madvise: malloc returning memory, every frame
        if (madvise((void *)f->x[0], (size_t)f->x[1], (int)f->x[2]) == 0) {
            done(f, 0);
        } else {
            const int error = errno;
            if (P->managed && P->refused_advice < 3) { // memory that is not given back adds up
                P->refused_advice++;
                vm_address_t at = (vm_address_t)f->x[0];
                vm_size_t size = 0;
                vm_region_extended_info_data_t info = { 0 };
                mach_msg_type_number_t words = VM_REGION_EXTENDED_INFO_COUNT;
                mach_port_t object = MACH_PORT_NULL;
                vm_region_64(mach_task_self(), &at, &size, VM_REGION_EXTENDED_INFO, (vm_region_info_t)&info, &words, &object);
                ik_log("[%d] madvise(0x%llx, 0x%llx, %d): %s; region 0x%llx size 0x%llx prot %d kind %d share %d references %d depth %d\n",
                       P->number, (unsigned long long)f->x[0], (unsigned long long)f->x[1], (int)f->x[2], strerror(error),
                       (unsigned long long)at, (unsigned long long)size, info.protection, info.user_tag, info.share_mode,
                       info.ref_count, info.shadow_depth);
            }
            fail(f, error);
        }
    } else if (num == 338) {
        const char *path = guest_string(f->x[0]);
        if ((strncmp(path, "/System/", 8) != 0 && strncmp(path, "/usr/", 5) != 0) ||
            strcmp(path, P->exec_path) == 0 || strcmp(path, TRAMPOLINES) == 0 ||
            (P->first_process && !strstr(path, ".dylib") && !strstr(path, ".framework")) ||
            (P->sees_system && !P->first_process && !ik_in_dyld(f->lr)))
            return false;
        fail(f, ENOENT);
    } else {
        return false;
    }
#ifdef IK_HOST_TEST
    if (num != 75 && num != 338) ik_log("routine %d(0x%llx, 0x%llx) done\n", num, (unsigned long long)f->x[0], (unsigned long long)f->x[1]);
#endif
    g_quiet++;
    return true;
}

extern uint64_t ik_raw_trap(const uint64_t *args, long number);

// Port, message, semaphore and timer traps act on the caller's own port space,
// so the guest (which lives in our process) can use the real ones.
static bool passes_to_kernel(int64_t num) {
    switch (num) {
    case -16: case -18: case -19: case -20: case -21: case -22: case -23: case -24: case -25:
    case -26: case -27: case -28: case -29: case -31: case -33: case -34: case -35: case -36:
    case -100: // iokit_user_client_trap: how the GPU driver talks to its hardware half
    case -37: case -38: case -40: case -41: case -42: case -43: case -47: case -50: case -59: case -60:
    case -46: // pid_for_task
    case -61: case -70: case -72: case -76: case -77: case -89: case -90: case -91: case -92: case -93: case -94:
    case -95: // mk_timer_arm_leeway: the window server keeps the time of its frames with it
        return true;
    default:
        return false;
    }
}

// Memory the guest allocated. It may map over these, and over nothing else.

static void note_owned(vm_address_t at, vm_size_t size) {
    if (g_owned_count == 4096) return;
    g_owned[g_owned_count].at = at;
    g_owned[g_owned_count].size = size;
    g_owned_count++;
}

static bool guest_owns(vm_address_t at, vm_size_t size) {
    for (int i = 0; i < g_owned_count; i++)
        if (at >= g_owned[i].at && size <= g_owned[i].size && at - g_owned[i].at <= g_owned[i].size - size)
            return true;
    return false;
}

static void forget_owned(vm_address_t at, vm_size_t size) {
    const vm_address_t end = at + size;
    for (int i = 0; i < g_owned_count;) {
        const vm_address_t from = g_owned[i].at, to = from + g_owned[i].size;
        if (to <= at || from >= end) { i++; continue; }
        if (from < at && to > end) { // a hole in the middle
            g_owned[i].size = at - from;
            note_owned(end, to - end);
            return;
        }
        if (from < at) g_owned[i++].size = at - from;
        else if (to > end) { g_owned[i].at = end; g_owned[i++].size = to - end; }
        else g_owned[i] = g_owned[--g_owned_count];
    }
}

// What a program gives back is really given back: its addresses are few, and SpringBoard
// alone turns over gigabytes. Its library copy, its own code and its first stack stay.
// Called with g_syscall_lock held.
static bool guest_releases(uint64_t address, uint64_t length) {
    const uint64_t page = (uint64_t)getpagesize(), at = address & ~(page - 1), end = (address + length + page - 1) & ~(page - 1);
    if (!length || !at || end <= at) return true;
    if (ik_in_guest_image(at) || ik_in_guest_image(end - 1)) return true;
    for (int i = 0; i < g_process_count; i++) {
        const uint64_t stack = (uint64_t)g_processes[i]->stack;
        if (stack && at < stack + STACK_BYTES && stack < end) return true;
    }
    if (vm_deallocate(mach_task_self(), (vm_address_t)at, (vm_size_t)(end - at)) != KERN_SUCCESS) return false;
    forget_owned((vm_address_t)at, (vm_size_t)(end - at));
    return true;
}

// The kernel lets a task register its restartable ranges once, and the app's
// own Objective-C runtime already has. Answer the guest's request ourselves
// (task_restartable.defs, subsystem 8000) with a plain MIG success reply.
//
// The task the guest sees is the whole app, so requests to end or freeze it, or
// to replace its exception ports, are refused. launchd also replaces its own
// bootstrap, registered and host special ports: it is told that worked.
static bool host_exception_ports(uint64_t message, const mach_msg_header_t *header);

static bool answered_locally(uint64_t message) {
    mach_msg_header_t header;
    if (!copy_in(&header, message, sizeof header)) return false;
    ik_log("  message id %d\n", header.msgh_id);
    if (header.msgh_id == 415 && P->first_process) return host_exception_ports(message, &header);
    kern_return_t answer;
    switch (header.msgh_id) {
    case 8000: case 8001: answer = KERN_SUCCESS; break;
    case 3401: case 3407: case 3413: case 3415: // task_terminate, _suspend, _set/_swap_exception_ports
        answer = KERN_DENIED;
        break;
    case 3403: case 3410: case 413: case 414: // mach_ports_register, task_ and host_set_special_port, host_set_exception_ports
        if (!P->first_process) return false;
        answer = KERN_SUCCESS;
        if (header.msgh_id == 413) { // host_set_special_port: a port after the count, the slot after its NDR record
            uint32_t port = 0, slot = 0;
            if (copy_in(&port, message + 28, sizeof port) && copy_in(&slot, message + 48, sizeof slot))
                ik_log("  host special port %u: 0x%x\n", slot, port);
            if (slot == 22 && !g_launchd_port) { // the slot of launchd's system domain
                g_launchd_port = port;
                ik_log("  kept: launchd takes requests on 0x%x\n", port);
            }
        }
        break;
    default: return false;
    }
    if (header.msgh_id < 8000) ik_log("  answered here: %d\n", answer);
    struct { mach_msg_header_t head; uint8_t ndr[8]; kern_return_t result; } reply = { 0 };
    reply.head.msgh_bits = MACH_MSGH_BITS(0, MACH_MSG_TYPE_MOVE_SEND_ONCE);
    reply.head.msgh_size = sizeof reply;
    reply.head.msgh_local_port = header.msgh_local_port;
    reply.head.msgh_id = header.msgh_id + 100;
    reply.ndr[4] = 1; // little endian integers, as in NDR_record
    reply.result = answer;
    return copy_out(message, &reply, sizeof reply);
}

// A request to IOKit about a service that Brew plays itself, such as the display.
static bool iokit_answers(ik_frame *f, uint32_t id) {
    // With MACH64_MSG_VECTOR the first argument describes the message instead.
    struct { uint64_t from, into; uint32_t size, room; } where =
        { f->x[0], 0, (uint32_t)(f->x[2] >> 32), (uint32_t)f->x[6] };
    if ((f->x[1] & 0x100000000ull) && !copy_in(&where, f->x[0], sizeof where)) return false;
    ik_iokit_request message = { .from = where.from, .size = where.size, .room = where.room,
                           .to = (uint32_t)f->x[3], .reply = (uint32_t)(f->x[3] >> 32), .id = id };
    if (f->x[1] & 2 /* receive */) message.into = where.into ? where.into : where.from;
    uint64_t result;
    if (!ik_iokit_message(&message, &result)) return false;
    f->x[0] = result;
    return true;
}

// iOS has answered io_service_open_extended: did it say no?
static void iokit_opened(const ik_frame *f, uint64_t ports, uint64_t into) {
    struct { mach_msg_header_t head; uint32_t words[3]; } answer; // count, port; or NDR record, error
    if (!copy_in(&answer, into, sizeof answer) || answer.head.msgh_id != 2962) return;
    bool complex = answer.head.msgh_bits & MACH_MSGH_BITS_COMPLEX;
    if (complex ? answer.words[1] : !answer.words[2]) return;
    ik_iokit_request message = { .into = into, .room = (uint32_t)f->x[6], .to = (uint32_t)ports,
                                 .reply = (uint32_t)(ports >> 32), .id = 2862 };
    ik_iokit_refused(&message);
}

// host_get_exception_ports: who handles crashes of the whole system. The reply
// has room for 32 handlers; we say there is one entry and nobody in it.
static bool host_exception_ports(uint64_t message, const mach_msg_header_t *header) {
#pragma pack(push, 4)
    struct {
        mach_msg_header_t head;
        mach_msg_body_t body;
        mach_msg_port_descriptor_t handlers[32];
        uint8_t ndr[8];
        uint32_t count, mask, behavior, flavor;
    } reply;
#pragma pack(pop)
    uint32_t mask = 0;
    memset(&reply, 0, sizeof reply);
    if (!copy_in(&mask, message + 32, sizeof mask)) return false; // after the header and NDR record
    reply.head.msgh_bits = MACH_MSGH_BITS_COMPLEX | MACH_MSGH_BITS(0, MACH_MSG_TYPE_MOVE_SEND_ONCE);
    reply.head.msgh_size = sizeof reply;
    reply.head.msgh_local_port = header->msgh_local_port;
    reply.head.msgh_id = header->msgh_id + 100;
    reply.body.msgh_descriptor_count = 32;
    for (int i = 0; i < 32; i++) {
        reply.handlers[i].disposition = MACH_MSG_TYPE_MOVE_SEND;
        reply.handlers[i].type = MACH_MSG_PORT_DESCRIPTOR;
    }
    reply.ndr[4] = 1;
    reply.count = 1;
    reply.mask = mask;
    reply.behavior = EXCEPTION_DEFAULT;
    reply.flavor = THREAD_STATE_NONE;
    ik_log("  answered here: no handlers\n");
    return copy_out(message, &reply, sizeof reply);
}

// ---- Who sent a message. iOS stamps every message with the sender's process,
// which is the same one for all guests. launchd and the services tell programs
// apart by it, so we note each send and correct the stamp on arrival.
//
// With helpers the stamp is right about the process, but several guests share each
// one, and a port is called something else on the other side. shared.c follows both.

// The ports a message carries, in order. `at` is the whole message, header first.
static uint32_t carried_ports(uint64_t at, uint32_t size, uint32_t names[SH_PORTS]) {
    uint32_t count = 0, found = 0;
    if (size < 28 || !copy_in(&count, at + 24, sizeof count)) return 0;
    for (uint64_t from = at + 28; count && found < SH_PORTS && from + 12 <= at + size; count--) {
        uint32_t words[4] = { 0 };
        if (!copy_in(words, from, from + 16 <= at + size ? 16 : 12)) break;
        uint32_t kind = words[2] >> 24; // 0 a port, 4 a guarded port, else memory
        if (kind == 0) names[found++] = words[0];
        else if (kind == 4) names[found++] = words[3];
        from += kind == 0 ? 12 : 16;
    }
    return found;
}

// Before a send. Returns the note's index, or -1 if no guest will receive it.
static int note_send(uint32_t bits, uint32_t to, uint32_t reply, uint32_t id, uint32_t size, uint64_t from) {
    mach_port_type_t type = 0;
    // Any right counts, not only one whose receiver is known: a new connection's
    // receiving end may itself still be on its way to the service in a message.
    if (!sh_knows(S, getpid(), to) &&
        (mach_port_type(mach_task_self(), to, &type) != KERN_SUCCESS ||
         !(type & (MACH_PORT_TYPE_RECEIVE | MACH_PORT_TYPE_SEND)))) return -1;
    sh_message m = { .to = to, .reply = reply, .id = id, .size = size,
                     .reply_once = MACH_MSGH_BITS_LOCAL(bits) == MACH_MSG_TYPE_MOVE_SEND_ONCE };
    if (bits & MACH_MSGH_BITS_COMPLEX) m.count = carried_ports(from, size, m.ports);
    return sh_send(S, getpid(), P->pid, &m);
}

static void forget_send(int at) { sh_forget(S, at); }

// After a receive: the sender's number, or 0 if unknown. `real`: the process iOS names.
static int find_sender(const mach_msg_header_t *head, uint64_t at, int real) {
    sh_message m = { .to = head->msgh_local_port, .reply = head->msgh_remote_port, .id = (uint32_t)head->msgh_id,
                     .size = head->msgh_size, .real = real,
                     .reply_once = MACH_MSGH_BITS_REMOTE(head->msgh_bits) == MACH_MSG_TYPE_PORT_SEND_ONCE };
    if (head->msgh_bits & MACH_MSGH_BITS_COMPLEX) m.count = carried_ports(at, head->msgh_size, m.ports);
    return sh_receive(S, getpid(), &m);
}

// `at` is the message, `trailer` what follows it, padded to 4 bytes. True if the
// trailer was changed.
static bool correct_sender(const mach_msg_header_t *head, uint64_t at, mach_msg_audit_trailer_t *trailer, size_t have) {
    const bool stamped = have >= sizeof *trailer && trailer->msgh_trailer_size >= sizeof *trailer;
    const int real = stamped ? (int)trailer->msgh_audit.val[5] : 0;
    int pid = find_sender(head, at, real); // also settles the note and the reply right
    if (!stamped || !sh_is_family(S, real)) return false;
    if (!pid) {
        ik_log("  sender unknown: id 0x%x size %u on port 0x%x\n", head->msgh_id, head->msgh_size, head->msgh_local_port);
        return false;
    }
    for (int i = 1; i <= 4; i++) trailer->msgh_audit.val[i] = uid_of((uint64_t)pid);
    trailer->msgh_audit.val[5] = (uint32_t)pid;
    return true;
}

// The same for a message received into guest memory.
static void correct_received(uint64_t at) {
    mach_msg_header_t head;
    mach_msg_audit_trailer_t trailer;
    if (!copy_in(&head, at, sizeof head) || head.msgh_size < sizeof head) return;
    uint64_t after = at + ((head.msgh_size + 3) & ~3u);
    size_t have = copy_in(&trailer, after, 8) && trailer.msgh_trailer_size >= sizeof trailer &&
                  copy_in(&trailer, after, sizeof trailer) ? sizeof trailer : 0;
    if (correct_sender(&head, at, &trailer, have)) copy_out(after, &trailer, sizeof trailer);
}

// ---- Threads. A guest thread is a host thread running on the guest's stack.

#define BSDTHREAD_TSD_BASE_SET 0x10000000u

static pthread_mutex_t g_syscall_lock = PTHREAD_RECURSIVE_MUTEX_INITIALIZER;

typedef struct { uint64_t func, arg, stack, self, flags; process *owner; } new_thread;

// Who waits where. A program that hangs makes no more calls, so its log just ends; near
// the end of a run this says what each of its threads is doing.
typedef struct {
    _Atomic bool taken, inside;  // inside a call, or in the program's own code
    _Atomic uint64_t since;      // when that began
    int number;
    int64_t call;
    uint64_t x[6], lr, fp;
    mach_port_t thread;
    bool draws;                  // it gives the display its pictures
    bool main;                   // the program's first thread
    uint64_t told;               // the `since` of the last wait of its that is in the log
} whereabouts;
static whereabouts g_whereabouts[512];
static _Thread_local whereabouts *t_whereabouts;
static _Thread_local bool t_main;
static _Thread_local uint64_t t_guest_fp; // of a call that came as a trap

static whereabouts *my_whereabouts(void) {
    for (int i = 0; !t_whereabouts && i < 512; i++) {
        if (atomic_exchange(&g_whereabouts[i].taken, true)) continue;
        t_whereabouts = &g_whereabouts[i];
        t_whereabouts->thread = pthread_mach_thread_np(pthread_self());
        t_whereabouts->draws = false;
        t_whereabouts->main = t_main;
    }
    return t_whereabouts;
}

// What launchd gave out for which service, so that the log can say whose answer is waited for.
// A connection to a service has a port of its own, sent there with the first message.
typedef struct { _Atomic uint32_t port; uint32_t service; char name[64]; } handed_out;
static handed_out g_given[1024];
static _Atomic uint32_t g_given_count;

static void note_given(uint32_t port, uint32_t service, const char *name) {
    const uint32_t at = atomic_fetch_add(&g_given_count, 1) % 1024;
    g_given[at].port = 0; // not to be read while it changes
    g_given[at].service = service;
    strlcpy(g_given[at].name, name, sizeof g_given[at].name);
    g_given[at].port = port;
}

static const handed_out *find_given(uint32_t port) {
    const uint32_t count = g_given_count;
    for (uint32_t i = 1; port && i <= count && i <= 1024; i++) // the newest first: names of ports are used again
        if (g_given[(count - i) % 1024].port == port) return &g_given[(count - i) % 1024];
    return NULL;
}

static const char *given_name(uint32_t port) {
    const handed_out *found = find_given(port);
    return found ? found->name : NULL;
}

// Names of services, in the order they came up.
typedef struct { _Atomic int count; char names[256][64]; } name_list;
static name_list g_offering, g_hung_up; // offered by a program in here; given up on by Brew

static bool is_listed(const name_list *list, const char *name) {
    const int count = list->count;
    for (int i = 0; i < count && i < 256; i++) if (strncmp(list->names[i], name, 63) == 0) return true;
    return false;
}

static void add_name(name_list *list, const char *name) {
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&lock);
    if (list->count < 256 && !is_listed(list, name)) {
        strlcpy(list->names[list->count], name, sizeof list->names[0]);
        list->count++; // only now may it be read
    }
    pthread_mutex_unlock(&lock);
}

static void log_whereabout(const whereabouts *w, double seconds) {
    if (w->inside) {
        if (w->call == 368) return; // a worker without work
        const char *service = w->call == -47 || w->call == -31 ? given_name((uint32_t)w->x[3]) : NULL;
        ik_log("[%d] waits for %.1f s in call %lld(0x%llx, 0x%llx, 0x%llx, 0x%llx)%s%s\n", w->number, seconds, (long long)w->call,
               (unsigned long long)w->x[0], (unsigned long long)w->x[1], (unsigned long long)w->x[2], (unsigned long long)w->x[3],
               service ? " for " : "", service ? service : "");
        ik_log_stack(w->lr, w->fp);
        return;
    }
    arm_thread_state64_t state;
    mach_msg_type_number_t words = ARM_THREAD_STATE64_COUNT;
    if (thread_suspend(w->thread) != KERN_SUCCESS) return;
    kern_return_t kr = thread_get_state(w->thread, ARM_THREAD_STATE64, (thread_state_t)&state, &words);
    thread_resume(w->thread);
    if (kr != KERN_SUCCESS) return;
    ik_log("[%d] has made no call for %.1f s, busy with %s code\n", w->number, seconds,
           ik_in_guest_image(state.__pc) ? "its own" : "Brew's");
    ik_log_stack(state.__pc, state.__fp);
}

static void log_whereabouts(void) {
    const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW), long_time = 5000000000ull;
    for (int number = 2; number < 64; number++)
        for (int i = 0; i < 512; i++) {
            const whereabouts *w = &g_whereabouts[i];
            const uint64_t since = w->since;
            if (!w->taken || w->number != number || !since || now < since + (w->draws ? 0 : long_time)) continue;
            log_whereabout(w, (double)(now - since) / 1e9);
        }
}

// Calls that take as long as somebody else does.
static bool may_wait(int64_t num) {
    switch (num) {
    case -31: case -32: case -47: case -36: case -37: case -38: case -39: case -59: case -60: case -61: case -62: case -90:
    case 93: case 230: case 271: case 334: case 363: case 368: case 369: case 374: case 375: case 394: case 407:
    case 417: case 420: case 423: case 515: case 544:
        return true;
    default:
        return num >= 301 && num <= 312; // locks
    }
}

// Every ten seconds: the memory Brew uses, and what keeps each program busy.
static void log_work(void) {
    task_vm_info_data_t memory = { 0 };
    mach_msg_type_number_t words = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&memory, &words) == KERN_SUCCESS)
        ik_log("memory: uses %llu MB (at most %lld so far), may use %llu MB more\n", (unsigned long long)memory.phys_footprint >> 20,
               (long long)memory.ledger_phys_footprint_peak >> 20, (unsigned long long)memory.limit_bytes_remaining >> 20);
    if (memory.virtual_size) ik_log("addresses: %llu MB in use, %llu MB of them for the library\n", (unsigned long long)memory.virtual_size >> 20,
                                    (unsigned long long)(cache_reserved() >> 20));
    int busy[64] = { 0 }; // tenths of a percent of one core
    for (int i = 0; i < 512; i++) {
        const whereabouts *w = &g_whereabouts[i];
        thread_basic_info_data_t info;
        words = THREAD_BASIC_INFO_COUNT;
        if (w->taken && w->number > 0 && w->number < 64 &&
            thread_info(w->thread, THREAD_BASIC_INFO, (thread_info_t)&info, &words) == KERN_SUCCESS)
            busy[w->number] += info.cpu_usage;
    }
    for (int n = 0; n < g_process_count; n++) {
        process *p = g_processes[n];
        if (p->finished) continue;
        uint32_t times[CALL_KINDS], all = 0;
        uint64_t spent[CALL_KINDS];
        for (int i = 0; i < CALL_KINDS; i++) {
            all += times[i] = atomic_exchange(&p->times[i], 0);
            spent[i] = atomic_exchange(&p->spent[i], 0);
        }
        char most[400] = "";
        for (int rank = 0; rank < 5; rank++) {
            int top = 0;
            for (int i = 1; i < CALL_KINDS; i++) if (spent[i] > spent[top]) top = i;
            if (spent[top] < 5000000) break; // 5 ms
            const int num = top < UNIX_CALLS ? top : UNIX_CALLS - top;
            const size_t used = strlen(most);
            snprintf(most + used, sizeof most - used, ", %d %s %u times %.0f ms", num, name_of(num), times[top], (double)spent[top] / 1e6);
            spent[top] = 0;
        }
        const char *name = strrchr(p->exec_path, '/');
        ik_log("work of %d %s: %.0f%% of a core, %u calls%s\n", p->number, name ? name + 1 : p->exec_path,
               busy[p->number & 63] / 10.0, all, most);
    }
}

// How far SpringBoard and the window server have come, by their first threads.
static void log_progress(void) {
    const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    for (int i = 0; i < 512; i++) {
        const whereabouts *w = &g_whereabouts[i];
        const uint64_t since = w->since;
        if (!w->taken || !w->main || !since || w->number < 2 || w->number > g_process_count) continue;
        const process *p = g_processes[w->number - 1];
        if (!p->shell && !strstr(p->exec_path, "/backboardd")) continue;
        ik_log("first thread of %s:\n", p->exec_path);
        log_whereabout(w, now > since ? (double)(now - since) / 1e9 : 0);
    }
}

// The thread that draws should be back sixty times a second. Where it stays longer is told
// while it is there, and each of its calls with the time it took. Both up to a point.
static void watch_drawing(void) {
    static int times;
    const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    for (int i = 0; i < 512 && times < 40; i++) {
        whereabouts *w = &g_whereabouts[i];
        const uint64_t since = w->since;
        if (!w->taken || !w->draws || !since || w->told == since || now < since + 300000000ull) continue;
        w->told = since;
        times++;
        log_whereabout(w, (double)(now - since) / 1e9);
    }
}

static void note_drawing(const whereabouts *w, uint64_t result, uint64_t began, uint64_t now) {
    static uint64_t first;
    static int lines;
    if (!first) first = began;
    if (lines >= 2500 || (lines >= 800 && now < began + 20000000ull)) return; // later on, only what takes longer than a frame
    lines++;
    char more[128] = "";
    if (w->call == -95 || w->call == -93) {
        mach_timebase_info_data_t base;
        mach_timebase_info(&base);
        const double ticks = (double)w->x[w->call == -95 ? 2 : 1] - (double)mach_absolute_time();
        snprintf(more, sizeof more, ", up in %.1f ms", ticks * base.numer / base.denom / 1e6);
    } else if (w->call == -47 && (w->x[1] & 1) && !(w->x[1] & 0x100000000ull)) {
        const uint32_t id = (uint32_t)(w->x[4] >> 32);
        char kind[64] = "";
        if (id == 2865) ik_iokit_class((uint32_t)w->x[3], kind, sizeof kind);
        snprintf(more, sizeof more, ", message %u %s", id, kind);
    }
    const bool hushed = ik_hush(false);
    ik_log("draw %.1f: %lld(0x%llx, 0x%llx, 0x%llx, 0x%llx) -> 0x%llx in %.1f ms%s\n", (double)(began - first) / 1e6,
           (long long)w->call, (unsigned long long)w->x[0], (unsigned long long)w->x[1], (unsigned long long)w->x[2],
           (unsigned long long)w->x[3], (unsigned long long)result, (double)(now - began) / 1e6, more);
    ik_hush(hushed);
}

static void dyld_syscall(ik_frame *f);
static _Thread_local bool t_locked; // this thread is inside a call that holds the lock

// Runs guest code. A program can end in the middle of a call (reboot, a crash),
// and the jump out of it must not leave everyone else waiting for the lock.
static int run_guest(const void *entry, void *sp, const uint64_t regs[6]) {
    int code = ik_execute(dyld_syscall, entry, sp, regs);
    ik_hush(false);
    if (t_whereabouts) {
        t_whereabouts->since = 0;
        t_whereabouts->taken = false;
        t_whereabouts = NULL;
    }
    if (t_locked) {
        t_locked = false;
        pthread_mutex_unlock(&g_syscall_lock);
    }
    return code;
}

// What an ended thread asked to have released, its stack mostly.
static _Thread_local uint64_t t_left_stack, t_left_size;

static void *thread_main(void *context) {
    new_thread t = *(new_thread *)context;
    free(context);
    P = t.owner;
    ik_set_guest_tsd(t.self + g_tsd_offset);
    mach_port_t port = pthread_mach_thread_np(pthread_self());
    const uint64_t regs[6] = { t.self, port, t.func, t.arg, t.stack, t.flags | BSDTHREAD_TSD_BASE_SET };
    ik_log("thread %x started\n", port);
    run_guest((const void *)g_thread_start, (void *)(t.stack & ~15ull), regs);
    ik_log("thread %x finished\n", port);
    if (t_left_stack && t_left_size) {
        pthread_mutex_lock(&g_syscall_lock);
        guest_releases(t_left_stack, t_left_size);
        pthread_mutex_unlock(&g_syscall_lock);
    }
    return NULL;
}

// ---- Grand Central Dispatch. The kernel owns the worker threads: libdispatch
// asks for N of them and each starts in libpthread's start_wqthread.
#define WQ_STACK      (512u << 10)
#define WQ_MAX        16
#define WQ_PRIO_QOS   0x00004000u
#define WQ_REUSE      0x00020000u
#define WQ_NEWSPI     0x00040000u
#define WQ_TSD_SET    0x00200000u


// ---- Kernel events. libdispatch registers its sources (ports, timers) with the
// kernel, which starts a worker carrying whatever fired. The registrations go to
// a host kqueue of ours; one pump thread per process waits on it and hands each
// event to a worker.
//
// An event belongs to a loop: 0 is the process-wide one, any other id is a
// "workloop" (one dispatch queue), which only one worker may serve at a time.
typedef struct { // struct kevent_qos_s, which the SDK does not publish
    uint64_t ident;
    int16_t filter;
    uint16_t flags;
    int32_t qos;
    uint64_t udata;
    uint32_t fflags, xflags;
    int64_t data;
    uint64_t ext[4];
} guest_event;
_Static_assert(sizeof(guest_event) == 72, "kevent_qos_s layout");

#define EVENT_ADD        0x0001
#define EVENT_DELETE     0x0002
#define EVENT_RECEIPT    0x0040
#define EVENT_ERROR      0x4000
#define FILTER_READ      (-1)
#define FILTER_WRITE     (-2)
#define FILTER_VNODE     (-4)
#define FILTER_PROC      (-5)
#define FILTER_TIMER     (-7)
#define FILTER_MACHPORT  (-8)
#define FILTER_USER      (-10)
#define FILTER_MEMORY    (-14)
#define FILTER_WORKLOOP  (-17)
#define KEVENT_IMMEDIATE 0x1
#define KEVENT_ERRORS    0x2
// EVFILT_WORKLOOP commands and modifiers (sys/event_private.h).
#define WL_COMMANDS      0x8000000fu
#define WL_REQUEST       0x00000001u
#define WL_SYNC_WAIT     0x00000004u
#define WL_SYNC_WAKE     0x00000008u
#define WL_END_OWNER     0x00000020u
#define WL_FIND_OWNER    0x00000080u
#define WL_IGNORE_STALE  0x00000100u
#define PRIORITY_MANAGER    0x02000000u
#define PRIORITY_OVERCOMMIT 0x80000000u

#define WQ_OVERCOMMIT 0x00010000u
#define WQ_KEVENT     0x00080000u
#define WQ_MANAGER    0x00100000u
#define WQ_WORKLOOP   0x00400000u

#define MAX_LOOPS  1024
#define MAX_KNOTES 8192
#define EVENT_LIST 16         // what the kernel gives a worker room for
#define EVENT_DATA (64u << 10) // received messages

typedef struct pending {
    struct pending *next;
    guest_event event;
    void *data; // the message the event points at
} pending;

typedef struct {
    bool used, manager, served;
    uint64_t id;
    uint32_t server;     // thread port of the worker serving it
    uint32_t owner;      // thread that holds the queue without being its worker
    bool requested;      // the queue has work and wants a worker
    guest_event request;
    pending *first, *last;
} event_loop;

typedef struct { bool used; int16_t filter; uint64_t ident, udata, loop; int32_t qos; } knote;

// A thread's place in the line for a queue (dispatch_sync), from when it starts to wait, or
// is told to go on before it even waits, until the place is given up.
typedef struct {
    bool used, waiting, woken, gone; // gone: given up while the thread was still waiting
    uint64_t loop, ident;            // the queue, and the thread
} queue_place;
#define MAX_PLACES 256

typedef struct event_queue {
    int fd;
    event_loop loops[MAX_LOOPS]; // [0] process-wide, [1] its manager
    knote notes[MAX_KNOTES];
    queue_place places[MAX_PLACES];
    bool woke; // somebody in `places` may go on
} event_queue;

// What the current worker is serving, and errors to hand it on its next entry.
static _Thread_local event_loop *t_loop;
static _Thread_local guest_event t_errors[EVENT_LIST];
static _Thread_local int t_error_count;

// Exported by libsystem_kernel but not declared. (syscall() cannot stand in for
// it: it passes seven arguments and this takes eight.)
extern int kevent_qos(int fd, const guest_event *changes, int count, guest_event *events, int room,
                      void *data, size_t *data_room, unsigned flags);

static int host_kevent(int fd, const guest_event *change, guest_event *out, void *data, size_t *room,
                       unsigned flags) {
    return kevent_qos(fd, change, change ? 1 : 0, out, 1, data, room, flags);
}

static uint32_t qos_index(int32_t priority) {
    uint32_t bits = ((uint32_t)priority >> 8) & 0x3F;
    return bits ? (uint32_t)__builtin_ctz(bits) + 1 : 0;
}

// The functions below up to guest_kevent need the process's wq_lock.

static event_loop *find_loop(event_queue *q, uint64_t id) {
    if (!id) return &q->loops[0];
    event_loop *spare = NULL;
    for (int i = 2; i < MAX_LOOPS; i++) {
        event_loop *l = &q->loops[i];
        if (l->used && l->id == id) return l;
        if (!spare && (!l->used || (!l->served && !l->requested && !l->owner && !l->first))) spare = l;
    }
    if (!spare) { ik_log("no room for another workloop\n"); return NULL; }
    memset(spare, 0, sizeof *spare);
    spare->used = true;
    spare->id = id;
    return spare;
}

static bool loop_ready(const event_loop *l) {
    if (!l->id && !l->manager) return l->first != NULL;
    return !l->served && (l->first || (l->requested && !l->owner));
}

static event_loop *ready_loop(process *p) {
    if (!p->events) return NULL;
    for (int i = 0; i < MAX_LOOPS; i++)
        if (p->events->loops[i].used && loop_ready(&p->events->loops[i])) return &p->events->loops[i];
    return NULL;
}

typedef struct { process *owner; uint8_t *memory; } new_worker;
static void process_ended(process *p, int code);
static void *worker_main(void *context);

// Starts enough threads for the waiting work, and wakes the idle ones.
static void provide_workers(process *p) {
    int needed = p->wq_wanted;
    if (p->events)
        for (int i = 0; i < MAX_LOOPS; i++)
            needed += p->events->loops[i].used && loop_ready(&p->events->loops[i]);
    if (!needed || !p->wq_start || p->wq_stop) return;
    pthread_cond_broadcast(&p->wq_wake);
    for (int missing = needed - p->wq_idle; missing > 0 && p->wq_threads < WQ_MAX; missing--) {
        // Room for the stack, alignment and libpthread's thread structure.
        size_t size = WQ_STACK + (size_t)p->pthread_size + 2 * (size_t)getpagesize();
        void *memory = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        pthread_t host;
        new_worker *w = malloc(sizeof *w);
        if (memory == MAP_FAILED || !w) { free(w); return; }
        *w = (new_worker){ p, memory };
        if (pthread_create(&host, NULL, worker_main, w)) { munmap(memory, size); free(w); return; }
        pthread_detach(host);
        p->wq_threads++;
    }
}

static void queue_event(event_loop *l, pending *item) {
    if (l->last) l->last->next = item; else l->first = item;
    l->last = item;
}

static knote *find_note(event_queue *q, const guest_event *e) {
    for (int i = 0; i < MAX_KNOTES; i++) {
        knote *n = &q->notes[i];
        if (n->used && n->ident == e->ident && n->filter == e->filter && n->udata == e->udata) return n;
    }
    return NULL;
}

static void *pump_main(void *context) {
    process *p = P = context;
    event_queue *q = p->events;
    for (;;) {
        pending *item = calloc(1, sizeof *item);
        size_t room = EVENT_DATA;
        if (!item || !(item->data = malloc(EVENT_DATA))) return NULL;
        int n = host_kevent(q->fd, NULL, &item->event, item->data, &room, 0);
        if (n != 1) {
            free(item->data);
            free(item);
            if (n == 0 || errno == EINTR) continue;
            if (!p->wq_stop) ik_log("process %d gets no more events: error %d\n", p->number, errno);
            return NULL; // the queue was closed
        }
        guest_event *e = &item->event;
        if (room == EVENT_DATA) { free(item->data); item->data = NULL; }
        if (p->managed && e->filter == FILTER_MACHPORT && e->ext[0] && item->data && !e->fflags) {
            mach_msg_header_t *head = (mach_msg_header_t *)e->ext[0]; // in item->data
            uint8_t *after = (uint8_t *)head + ((head->msgh_size + 3) & ~3u), *end = (uint8_t *)item->data + EVENT_DATA;
            correct_sender(head, e->ext[0], (mach_msg_audit_trailer_t *)after, after < end ? (size_t)(end - after) : 0);
        }
        pthread_mutex_lock(&p->wq_lock);
        if (p->wq_stop) { pthread_mutex_unlock(&p->wq_lock); return NULL; }
        knote *note = find_note(q, e);
        if (!note) { // unsubscribed while it was on its way: libdispatch traps on such an event
            ik_log("event for process %d: filter %d ident 0x%llx flags 0x%x came too late, dropped\n", p->number,
                   e->filter, (unsigned long long)e->ident, e->flags);
            pthread_mutex_unlock(&p->wq_lock);
            free(item->data);
            free(item);
            continue;
        }
        int32_t qos = note->qos;
        event_loop *l = note->loop ? find_loop(q, note->loop)
                                           : &q->loops[(uint32_t)qos & PRIORITY_MANAGER ? 1 : 0];
        ik_log("event for process %d: filter %d ident 0x%llx flags 0x%x fflags 0x%x data %lld loop 0x%llx\n",
               p->number, e->filter, (unsigned long long)e->ident, e->flags, e->fflags, (long long)e->data,
               l ? (unsigned long long)l->id : 0);
        if (l) {
            e->qos = qos;
            queue_event(l, item);
            provide_workers(p);
        }
        pthread_mutex_unlock(&p->wq_lock);
    }
}

static event_queue *event_queue_of(process *p) {
    if (p->events) return p->events;
    event_queue *q = calloc(1, sizeof *q);
    pthread_t host;
    if (!q || (q->fd = kqueue()) < 0) { free(q); return NULL; }
    q->loops[0].used = q->loops[1].used = q->loops[1].manager = true;
    p->events = q;
    if (pthread_create(&host, NULL, pump_main, p)) ik_log("no thread for events\n");
    else pthread_detach(host);
    return q;
}

// A workloop's own requests. libdispatch keeps the queue's state in one word and
// sends the value it acted on; if the word has moved on, the request is stale.
static queue_place *find_place(event_queue *q, uint64_t loop, uint64_t ident) {
    for (int i = 0; i < MAX_PLACES; i++)
        if (q->places[i].used && q->places[i].loop == loop && q->places[i].ident == ident) return &q->places[i];
    return NULL;
}

static int change_workloop(event_queue *q, event_loop *l, guest_event *e, queue_place **wait_for) {
    uint64_t state = 0;
    int error = 0;
    if (e->ext[1]) {
        if (!copy_in(&state, e->ext[1], sizeof state)) return EFAULT;
        state = __atomic_load_n((const uint64_t *)e->ext[1], __ATOMIC_ACQUIRE);
        if ((state & e->ext[2]) != (e->ext[3] & e->ext[2])) { e->ext[3] = state; error = ESTALE; }
    }
    // An outdated request changes nothing. WL_IGNORE_STALE only hides the error.
    if (error) return e->fflags & WL_IGNORE_STALE ? 0 : error;

    // A place that is given up for another thread, to let that one go on, has to be there:
    // if it is not, the thread is not in line yet, and libdispatch tries again.
    const uint32_t command = e->fflags & WL_COMMANDS;
    queue_place *place = command == WL_SYNC_WAIT || command == WL_SYNC_WAKE ? find_place(q, l->id, e->ident) : NULL;
    if (command == WL_SYNC_WAKE && (e->flags & EVENT_DELETE) && !place &&
        e->ident != pthread_mach_thread_np(pthread_self())) return ENOENT;

    if (e->fflags & WL_END_OWNER) l->owner = 0;
    if (e->fflags & WL_FIND_OWNER) {
        l->owner = (uint32_t)state & ~3u ? (uint32_t)state | 3u : 0;
        if (l->served && l->owner == (l->server | 3u)) l->owner = 0;
    }
    bool removes = e->flags & EVENT_DELETE;
    switch (command) {
    case WL_REQUEST:
        l->requested = !removes;
        if (!removes) l->request = *e;
        break;
    case WL_SYNC_WAIT:
    case WL_SYNC_WAKE:
        // `ident` is the waiting thread. It gives its place up when it is done. If another
        // thread does so, the one that waits is woken by it (filt_wlupdate, FILT_WLDROP).
        if (removes) {
            if (place && place->waiting) place->woken = place->gone = q->woke = true;
            else if (place) place->used = false;
            break;
        }
        for (int i = 0; !place && i < MAX_PLACES; i++) {
            if (q->places[i].used) continue;
            place = &q->places[i];
            *place = (queue_place){ .used = true, .loop = l->id, .ident = e->ident };
        }
        if (!place) { ik_log("no room for a thread that waits for a queue\n"); return ENOMEM; }
        if (command == WL_SYNC_WAKE) place->woken = q->woke = true;
        else if (!place->woken) { place->waiting = true; *wait_for = place; }
        break;
    }
    return 0;
}

// Only things that belong to the guest may be watched.
static bool may_watch(const guest_event *e) {
    switch (e->filter) {
    case FILTER_TIMER: case FILTER_MACHPORT: case FILTER_USER: case FILTER_MEMORY: return true;
    case FILTER_PROC: return e->ident == (uint64_t)getpid();
    case FILTER_READ: case FILTER_WRITE: case FILTER_VNODE: // a pretend socket never has news
        return owns_fd(e->ident) && strcmp(fd_path(e->ident), "socket") != 0;
    default: return false;
    }
}

// Removes a registration, and what fired for it but has not been handed over:
// the guest frees the memory `udata` points at once this returns.
static void forget_note(event_queue *q, const guest_event *e) {
    knote *note = find_note(q, e);
    if (note) note->used = false;
    for (int i = 0; i < MAX_LOOPS; i++) {
        event_loop *l = &q->loops[i];
        pending *before = NULL;
        for (pending *at = l->first, *next; at; at = next) {
            next = at->next;
            if (at->event.ident == e->ident && at->event.filter == e->filter && at->event.udata == e->udata) {
                if (before) before->next = next; else l->first = next;
                if (l->last == at) l->last = before;
                free(at->data);
                free(at);
            } else before = at;
        }
    }
}

// Tells launchd what became of a program it started. Needs its wq_lock.
#define PROC_EXIT       0x80000000u
#define PROC_EXEC       0x20000000u
#define PROC_EXITSTATUS 0x04000000u
static void queue_proc_event(event_queue *q, const knote *note, const guest_event *from, uint32_t what, int status) {
    event_loop *l = note->loop ? find_loop(q, note->loop) : &q->loops[(uint32_t)note->qos & PRIORITY_MANAGER ? 1 : 0];
    pending *item = l ? calloc(1, sizeof *item) : NULL;
    if (!item) return;
    if (from) item->event = *from;
    item->event.ident = note->ident;
    item->event.filter = FILTER_PROC;
    item->event.udata = note->udata;
    item->event.qos = note->qos;
    item->event.flags = 0x1a5 | (what == PROC_EXEC ? 0 : 0x8000 | 0x10); // the end is EV_EOF, EV_ONESHOT
    item->event.fflags = what;
    item->event.data = status;
    queue_event(l, item);
}

// A program launchd started has ended.
static void tell_launchd(int pid, int status) {
    process *launchd = g_processes[0];
    if (!launchd || !launchd->first_process) return;
    pthread_mutex_lock(&launchd->wq_lock);
    if (is_stand_in((uint64_t)pid)) g_stand_in_state[pid - STAND_IN_FIRST] = ENDED;
    event_queue *q = launchd->events;
    for (int i = 0; q && i < MAX_KNOTES; i++)
        if (q->notes[i].used && q->notes[i].filter == FILTER_PROC && q->notes[i].ident == (uint64_t)pid)
            queue_proc_event(q, &q->notes[i], NULL, PROC_EXIT | PROC_EXITSTATUS, status);
    provide_workers(launchd);
    pthread_mutex_unlock(&launchd->wq_lock);
}

static int change_note(event_queue *q, uint64_t loop, guest_event *e) {
    if (e->filter == FILTER_PROC && P->managed && (e->ident == 1 || is_stand_in(e->ident))) {
        // Our own numbers mean nothing to iOS, so these are kept here.
        knote *note = find_note(q, e);
        if (e->flags & EVENT_DELETE) { forget_note(q, e); return 0; }
        if (!(e->flags & EVENT_ADD) || note) return 0;
        for (int i = 0; i < MAX_KNOTES && !note; i++)
            if (!q->notes[i].used) note = &q->notes[i];
        if (!note) return ENOMEM;
        *note = (knote){ true, e->filter, e->ident, e->udata, loop, e->qos };
        if (e->ident == 1) return 0;
        if (g_stand_in_state[e->ident - STAND_IN_FIRST] == ENDED)
            queue_proc_event(q, note, e, e->fflags & (PROC_EXIT | PROC_EXITSTATUS), 0);
        else if ((e->fflags & PROC_EXEC) && !is_boot_task(e->ident) && g_stand_in_state[e->ident - STAND_IN_FIRST] != APP &&
                 g_stand_in_state[e->ident - STAND_IN_FIRST] != SHELL) // xpcproxy has turned into the service
            queue_proc_event(q, note, e, PROC_EXEC, 0);
        return 0;
    }
    if (!may_watch(e)) {
        // Also reached for a descriptor closed before its source was removed.
        if (e->flags & EVENT_DELETE) forget_note(q, e);
        else ik_log("  filter %d accepted, never fires\n", e->filter);
        return 0;
    }
    knote *note = find_note(q, e);
    if ((e->flags & EVENT_ADD) && !(e->flags & EVENT_DELETE)) {
        for (int i = 0; i < MAX_KNOTES && !note; i++)
            if (!q->notes[i].used) note = &q->notes[i];
        if (!note) return ENOMEM;
        *note = (knote){ true, e->filter, e->ident, e->udata, loop, e->qos };
    }
    guest_event out;
    int n = host_kevent(q->fd, e, &out, NULL, NULL, KEVENT_IMMEDIATE | KEVENT_ERRORS);
    int error = n < 0 ? errno : n == 1 && (out.flags & EVENT_ERROR) ? (int)out.data : 0;
    // EINPROGRESS: the event is out with a worker, and goes when it is done.
    if ((e->flags & EVENT_DELETE) && error != EINPROGRESS) forget_note(q, e);
    return error;
}

// Applies a list of changes. Failed ones are written to `errors`, as the kernel does.
static int apply_changes(process *p, uint64_t loop, uint64_t list, int count, guest_event *errors, int room) {
    int failed = 0;
    queue_place *wait_for = NULL;
    if (count <= 0) return 0;
    pthread_mutex_lock(&p->wq_lock);
    event_queue *q = event_queue_of(p);
    for (int i = 0; q && i < count && i < 64; i++) {
        guest_event e;
        if (!copy_in(&e, list + (uint64_t)i * sizeof e, sizeof e)) break;
        event_loop *l = find_loop(q, loop);
        int error = e.filter != FILTER_WORKLOOP ? change_note(q, loop, &e)
                  : l && loop ? change_workloop(q, l, &e, &wait_for) : EINVAL;
        ik_log("kevent loop 0x%llx: filter %d ident 0x%llx flags 0x%x fflags 0x%x qos 0x%x -> %d\n",
               (unsigned long long)loop, e.filter, (unsigned long long)e.ident, e.flags, e.fflags, e.qos, error);
        if ((error || (e.flags & EVENT_RECEIPT)) && failed < room) {
            e.flags |= EVENT_ERROR;
            e.data = error;
            errors[failed++] = e;
        }
    }
    provide_workers(p);
    if (q && q->woke) { q->woke = false; pthread_cond_broadcast(&p->wq_wake); }
    if (wait_for) { // until the queue is handed to this thread
        while (!failed && !p->wq_stop && !wait_for->woken) pthread_cond_wait(&p->wq_wake, &p->wq_lock);
        wait_for->waiting = false;
        if (wait_for->gone) wait_for->used = false;
    }
    pthread_mutex_unlock(&p->wq_lock);
    return failed;
}

// (kqueue or loop, changes, count, events, room, data, data room, flags). Events
// that fired are never returned from here: a worker brings them.
static void guest_kevent(ik_frame *f, uint64_t loop) {
    guest_event errors[EVENT_LIST];
    int room = (int)f->x[4] < EVENT_LIST ? (int)f->x[4] : EVENT_LIST;
    int n = apply_changes(P, loop, f->x[1], (int)f->x[2], errors, room);
    if (n && !copy_out(f->x[3], errors, (size_t)n * sizeof errors[0])) fail(f, EFAULT);
    else done(f, (uint64_t)n);
}

// A worker is done with its events and may leave more changes on its way out.
static void worker_return(uint64_t list, int count) {
    t_error_count = apply_changes(P, t_loop ? t_loop->id : 0, list, count, t_errors, EVENT_LIST);
}

// A worker parks by leaving the guest; its next job enters start_wqthread again
// on the same stack, flagged as reused.
static void *worker_main(void *context) {
    new_worker w = *(new_worker *)context;
    free(context);
    process *p = P = w.owner;
    uint8_t *memory = w.memory; // stack below, pthread structure above
    size_t page = (size_t)getpagesize();
    uint64_t self = ((uint64_t)memory + WQ_STACK + page - 1) & ~(uint64_t)(page - 1);
    mach_port_t port = pthread_mach_thread_np(pthread_self());
    uint32_t reuse = 0;
    // libpthread finds the loop's id in the word before the events.
    struct { uint64_t pad, id; guest_event events[EVENT_LIST]; } *given = calloc(1, sizeof *given);
    pthread_mutex_lock(&p->wq_lock);
    while (!p->wq_stop && given) {
        pending *held = NULL;
        int count = 0;
        uint32_t flags = WQ_TSD_SET | WQ_NEWSPI | reuse, qos = 0;
        if (t_error_count) { // still serving t_loop
            count = t_error_count;
            memcpy(given->events, t_errors, (size_t)count * sizeof t_errors[0]);
            t_error_count = 0;
        } else if ((t_loop = ready_loop(p))) {
            event_loop *l = t_loop;
            l->served = true;
            l->server = port;
            if (l->requested && !l->owner) {
                given->events[count++] = l->request;
                qos = qos_index(l->request.qos);
            }
            while (l->first && count < EVENT_LIST) {
                pending *item = l->first;
                l->first = item->next;
                if (!l->first) l->last = NULL;
                item->next = held;
                held = item;
                uint32_t wants = qos_index(item->event.qos);
                if (wants > qos) qos = wants;
                if ((uint32_t)item->event.qos & PRIORITY_OVERCOMMIT) flags |= WQ_OVERCOMMIT;
                given->events[count++] = item->event;
                if (!l->id && !l->manager) break; // unrelated events can run side by side
            }
        } else if (p->wq_wanted) {
            p->wq_wanted--;
        } else {
            p->wq_idle++;
            pthread_cond_wait(&p->wq_wake, &p->wq_lock);
            p->wq_idle--;
            continue;
        }
        if (t_loop) flags |= WQ_KEVENT | (t_loop->id ? WQ_WORKLOOP : 0) | (t_loop->manager ? WQ_MANAGER : 0);
        if (!t_loop || !t_loop->manager) flags |= WQ_PRIO_QOS | (qos ? qos : p->wq_qos);
        given->id = t_loop ? t_loop->id : 0;
        pthread_mutex_unlock(&p->wq_lock);

        ik_set_guest_tsd(self + p->tsd_offset);
        const uint64_t regs[6] = { self, port, (uint64_t)memory, t_loop ? (uint64_t)given->events : 0, flags,
                                   (uint64_t)count };
        int code = run_guest((const void *)p->wq_start, (void *)(self & ~15ull), regs);
        reuse = WQ_REUSE;
        if (code || p->exit_called) { // a fault, or exit(): the whole process is over
            process_ended(p, code);
            pthread_mutex_lock(&p->wq_lock);
            p->wq_stop = true;
            break;
        }
        for (pending *next; held; held = next) {
            next = held->next;
            free(held->data);
            free(held);
        }
        pthread_mutex_lock(&p->wq_lock);
        if (t_loop && !t_error_count) {
            t_loop->served = false;
            t_loop->server = 0;
            t_loop = NULL;
        }
    }
    pthread_mutex_unlock(&p->wq_lock);
    free(given);
    return NULL;
}

static void request_workers(int count, uint64_t priority) {
    pthread_mutex_lock(&g_wq_lock);
    uint32_t qos = qos_index((int32_t)priority);
    if (qos) g_wq_qos = qos;
    g_wq_wanted += count;
    provide_workers(P);
    pthread_mutex_unlock(&g_wq_lock);
}

// Before a process's memory goes away. True if it had threads of its own.
static bool stop_workers(process *p) {
    pthread_mutex_lock(&p->wq_lock);
    bool threads = p->wq_threads || p->events;
    p->wq_stop = true;
    if (p->events) close(p->events->fd); // ends the pump; the queue itself is left
    pthread_cond_broadcast(&p->wq_wake);
    pthread_mutex_unlock(&p->wq_lock);
    if (threads) usleep(50000);
    return threads;
}

// A system call with all eight arguments, which syscall() cannot pass. Host code
// is never patched, so this one reaches iOS.
static uint64_t raw_syscall(long number, const uint64_t args[8], bool *failed) {
    register uint64_t x0 __asm__("x0") = args[0];
    register uint64_t x1 __asm__("x1") = args[1];
    register uint64_t x2 __asm__("x2") = args[2];
    register uint64_t x3 __asm__("x3") = args[3];
    register uint64_t x4 __asm__("x4") = args[4];
    register uint64_t x5 __asm__("x5") = args[5];
    register uint64_t x6 __asm__("x6") = args[6];
    register uint64_t x7 __asm__("x7") = args[7];
    register long x16 __asm__("x16") = number;
    uint64_t carry;
    __asm__ volatile("svc #0x80\n cset %[carry], cs"
                     : "+r"(x0), "+r"(x1), [carry] "=&r"(carry)
                     : "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x6), "r"(x7), "r"(x16)
                     : "x17", "memory", "cc");
    *failed = carry != 0;
    return x0;
}

// Named semaphores, for all guests of this process. iOS keeps its own from apps, and a
// program only ever hands the address back, so it can be any.
typedef struct { char name[40]; dispatch_semaphore_t count; } named_semaphore;
static named_semaphore g_semaphores[32]; // under the syscall lock, but for waiting

static named_semaphore *semaphore_at(uint64_t at) {
    for (int i = 0; i < 32; i++)
        if (at == (uint64_t)&g_semaphores[i] && g_semaphores[i].count) return &g_semaphores[i];
    return NULL;
}

// The thread calls: register, create, terminate, and the address wait/wake pair
// that joins and locks use. None of them may hold the syscall lock.
static bool thread_syscall(ik_frame *f, int64_t num) {
    uint64_t a = f->x[0], b = f->x[1], c = f->x[2];
    switch (num) {
    case 366: { // bsdthread_register(thread_start, wq_start, size, data, datasize, ...)
        g_thread_start = a;
        g_wq_start = b;
        g_pthread_size = c;
        uint32_t offsets[3] = { 0 }; // tsd, return_to_kernel, mach_thread_self
        if (!copy_in(offsets, f->x[3] + 24, sizeof offsets)) { fail(f, EFAULT); return true; }
        g_tsd_offset = offsets[0];
        g_port_offset = offsets[2];
        // Features: dispatch function, fine priorities, bsdthread_ctl, set
        // self, maintenance, default QoS and kevent delivery (libdispatch
        // refuses to start without it) and workloops, which it uses either way.
        done(f, 0x400000DF);
        return true;
    }
    case 360: { // bsdthread_create(func, arg, stack, pthread, flags)
        ik_log("bsdthread_create(stack 0x%llx, self 0x%llx, flags 0x%llx)\n", (unsigned long long)c,
               (unsigned long long)f->x[3], (unsigned long long)f->x[4]);
        new_thread *t = malloc(sizeof *t);
        pthread_attr_t attr;
        pthread_t host;
        if (!t || !g_thread_start) { free(t); fail(f, ENOTSUP); return true; }
        *t = (new_thread){ a, b, c, f->x[3], f->x[4], P };
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        int error = pthread_create_suspended_np(&host, &attr, thread_main, t);
        pthread_attr_destroy(&attr);
        if (error) { free(t); fail(f, error); return true; }
        // The port must be in the thread's storage before this call returns:
        // pthread_join takes an empty slot to mean the thread is gone.
        mach_port_t port = pthread_mach_thread_np(host);
        uint64_t port_value = port;
        copy_out(f->x[3] + g_tsd_offset + g_port_offset, &port_value, sizeof port_value);
        done(f, f->x[3]);
        thread_resume(port);
        return true;
    }
    case 361: // bsdthread_terminate(free_address, size, port, join_semaphore)
        // We still stand on the stack that is to go: thread_main sees to it.
        t_left_stack = a;
        t_left_size = b;
        if (f->x[3]) semaphore_signal((semaphore_t)f->x[3]);
        // dispatch_main() ends the main thread and lives on in worker threads.
        if (pthread_equal(pthread_self(), P->main_thread)) P->main_left = true;
        ik_exit_guest(0);
    case 3: case 396: { // read from a pipe blocks, so it cannot hold the lock
        if (!is_pipe(a)) return false;
        char chunk[4096];
        ssize_t n = read((int)a, chunk, c < sizeof chunk ? (size_t)c : sizeof chunk);
        if (n < 0) fail(f, errno);
        else if (n && !copy_out(b, chunk, (size_t)n)) fail(f, EFAULT);
        else done(f, (uint64_t)n);
        return true;
    }
    case 230: case 417: { // poll(list, count, milliseconds)
        struct pollfd list[64];
        int asked[64], strange = 0;
        if (b > 64) { fail(f, EINVAL); return true; }
        if (b && !copy_in(list, a, b * sizeof list[0])) { fail(f, EFAULT); return true; }
        for (size_t i = 0; i < b; i++) {
            const char *path = list[i].fd < 0 ? NULL : fd_path((uint64_t)list[i].fd);
            asked[i] = list[i].fd;
            list[i].revents = 0;
            if (list[i].fd >= 0 && !path) strange++;
            if (!path || strcmp(path, "socket") == 0) list[i].fd = -1; // nobody ever calls on a pretend one
        }
        int n = poll(list, (nfds_t)b, strange ? 0 : (int)c);
        if (n < 0) { fail(f, errno); return true; }
        for (size_t i = 0; i < b; i++) {
            list[i].fd = asked[i];
            if (asked[i] >= 0 && !fd_path((uint64_t)asked[i])) list[i].revents = POLLNVAL;
        }
        if (b && !copy_out(a, list, b * sizeof list[0])) fail(f, EFAULT); else done(f, (uint64_t)(n + strange));
        return true;
    }
    case 92: case 406: { // fcntl(fd, command, lock): only the commands about locks, which may wait
        // 7 to 9 are for the whole process, 90 to 92 for this opening of the file; 10 and 93
        // have a time limit behind the lock, 66 and 94 name the owner. SQLite uses 90 and 92.
        struct { struct flock part; struct timespec limit; } lock;
        const bool timed = b == 10 || b == 93, asks = b == 7 || b == 66 || b == 92 || b == 94;
        if (!timed && !asks && b != 8 && b != 9 && b != 90 && b != 91) return false;
        const size_t size = timed ? sizeof lock : sizeof lock.part;
        if (!owns_fd(a)) { fail(f, EBADF); return true; }
        if (!copy_in(&lock, c, size)) { fail(f, EFAULT); return true; }
        if (fcntl((int)a, (int)b, &lock) < 0) fail(f, errno);
        else if (asks && !copy_out(c, &lock.part, sizeof lock.part)) fail(f, EFAULT);
        else done(f, 0);
        return true;
    }
    case 131: { // flock(fd, how)
        if (!owns_fd(a)) { fail(f, EBADF); return true; }
        int result, waits = 0;
        while ((result = flock((int)a, (int)b | LOCK_NB)) && errno == EWOULDBLOCK && !(b & LOCK_NB) && ++waits < 2000) usleep(5000);
        if (waits >= 2000) ik_log("  %s stays locked: going on without\n", fd_path(a));
        if (result && waits < 2000) fail(f, errno); else done(f, 0);
        return true;
    }
    case 271: case 420: { // sem_wait
        named_semaphore *it = semaphore_at(a);
        if (!it) { fail(f, EINVAL); return true; }
        dispatch_semaphore_wait(it->count, DISPATCH_TIME_FOREVER);
        done(f, 0);
        return true;
    }
    case 7: case 400: { // wait4(pid, status, options, rusage)
        if (P->first_process && is_stand_in(a)) {
            process *real = process_with(a);
            if (g_stand_in_state[a - STAND_IN_FIRST] != ENDED && (c & 1 /* WNOHANG */)) { done(f, 0); return true; }
            while (g_stand_in_state[a - STAND_IN_FIRST] != ENDED) usleep(20000);
            const sh_member *elsewhere = sh_member_with(S, (int)a);
            const int status = real && real->boot_task ? 0 : real ? (real->exit_code & 0xFF) << 8
                             : elsewhere ? (elsewhere->exit_code & 0xFF) << 8 : 0;
            if (b && !copy_out(b, &status, sizeof status)) fail(f, EFAULT); else done(f, a);
            return true;
        }
        process *child = NULL;
        for (int i = 0; i < g_process_count; i++)
            if (g_processes[i] != P && ((int)a == -1 || (int)a == 100 + g_processes[i]->number)) child = g_processes[i];
        if (!child) { fail(f, ECHILD); return true; }
        pthread_mutex_lock(&g_exit_lock);
        while (!child->finished && !(c & 1 /* WNOHANG */)) pthread_cond_wait(&g_exit_wake, &g_exit_lock);
        bool finished = child->finished;
        int status = (child->exit_code & 0xFF) << 8;
        pthread_mutex_unlock(&g_exit_lock);
        if (!finished) done(f, 0);
        else if (b && !copy_out(b, &status, sizeof status)) fail(f, EFAULT);
        else done(f, (uint64_t)(100 + child->number));
        return true;
    }
    case 334: case 423: { // semwait_signal: how sleep and nanosleep wait
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        int result = (int)syscall((int)num, (int)a, (int)b, (int)c, (int)f->x[3], (int64_t)f->x[4], (int32_t)f->x[5]);
#pragma clang diagnostic pop
        if (result < 0) fail(f, errno); else done(f, 0);
        return true;
    }
    case 111: case 410: // sigsuspend: no signals are ever delivered, so it sleeps
        ik_log("sigsuspend: thread sleeps\n");
        for (;;) sleep(3600);
    case 367: done(f, 0); return true; // workq_open
    case 374: case 375: // kevent_qos(fd, ...), kevent_id(workloop, ...)
        guest_kevent(f, num == 375 ? a : 0);
        return true;
    case 530: done(f, 0); return true; // kqueue_workloop_ctl: loops are made on first use
    case 478: done(f, 0); return true; // bsdthread_ctl: QoS hints
    case 331: done(f, 0); return true; // disable_threadsignal
    case 368: // workq_kernreturn(operation, item, count, priority)
        ik_log("workq op 0x%llx count %llu priority 0x%llx\n", (unsigned long long)a,
               (unsigned long long)c, (unsigned long long)f->x[3]);
        switch (a) {
        case 0x20: case 0x30: // request threads
            if (!g_wq_start || c > 64) { fail(f, EINVAL); return true; }
            request_workers((int)c, f->x[3]);
            done(f, 0);
            return true;
        case 0x04: ik_exit_guest(0); // the worker parks
        case 0x40: case 0x100: // it parks, handing back changes to its events
            worker_return(b, (int)c);
            ik_exit_guest(0);
        case 0x10: case 0x80: case 0x200: case 0x400: done(f, 0); return true;
        default: fail(f, ENOTSUP); return true;
        }
    case 297: case 298: case 299: case 300: case 301: case 302: case 303: case 304: case 305:
    case 306: case 307: case 308: case 309: case 312: { // psynch_*: pthread's mutexes, conditions, read-write locks
        // They work on addresses in this process, so iOS can do it. Many wait.
        bool failed;
        uint64_t args[8];
        memcpy(args, f->x, sizeof args);
        cache_ensure(args[0], 64); // the lock, and for a condition its mutex too
        if (num == 303 || num == 304) cache_ensure(args[4], 64);
        if (num == 305) cache_ensure(args[3], 64);
        uint64_t result = raw_syscall((long)num, args, &failed);
        if (failed) fail(f, (int)result); else done(f, result);
        return true;
    }
    case 515: case 516: case 544: { // ulock_wait, ulock_wake, ulock_wait2: on the guest's own memory
        cache_ensure(b, 8);
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        // ulock_wait2 takes nanoseconds (64 bits) and one more value.
        int result = num == 544 ? (int)syscall(544, (uint32_t)a, (void *)b, c, f->x[3], f->x[4])
                                : (int)syscall((int)num, (uint32_t)a, (void *)b, c, (uint32_t)f->x[3]);
#pragma clang diagnostic pop
        ik_log("ulock %lld(0x%x, 0x%llx, 0x%llx) -> %d\n", (long long)num, (uint32_t)a,
               (unsigned long long)b, (unsigned long long)c, result);
        if (result == -1) fail(f, errno); else done(f, (uint64_t)(int64_t)result);
        return true;
    }
    default:
        return false;
    }
}

static ik_display g_display;
static uint32_t g_screen[IK_SCREEN_W * IK_SCREEN_H];

static bool g_display_fresh;

void ik_set_display(const ik_display *display) { g_display = *display; g_display_fresh = true; }

// Frequent and self contained, so they bypass the log, the lock and the limit.
static bool display_syscall(ik_frame *f, int64_t num) {
    if (num == IK_CALL_SHOW) { done(f, (uint64_t)(int64_t)ik_panel_show((uint32_t)f->x[0])); return true; }
    if (num < IK_CALL_SCREEN || num > IK_CALL_INPUT) return false;
    if (!g_display.present || !g_display.input) { fail(f, ENOTSUP); return true; }
    if (num == IK_CALL_SCREEN) {
        const int32_t size[2] = { IK_SCREEN_W, IK_SCREEN_H };
        done(f, copy_out(f->x[0], size, sizeof size) ? (uint64_t)g_screen : 0);
    } else if (num == IK_CALL_PRESENT) {
        static int frames;
        if (g_display_fresh) { frames = 0; g_display_fresh = false; }
        if (++frames == 5) { ik_log("drawing goes on; not logged from here\n"); ik_mute_log(true); }
        g_display.present(g_screen, IK_SCREEN_W, IK_SCREEN_H);
        usleep(16000);
        done(f, 0);
    } else {
        int32_t point[2] = { 0, 0 };
        int input = g_display.input(point);
        done(f, copy_out(f->x[0], point, sizeof point) ? (uint64_t)input : IK_INPUT_QUIT);
    }
    return true;
}

// Names offered by guest processes (ikbrew's own lookup, see service.h).
static struct { char name[64]; uint32_t port; } g_services[16];
static int g_service_count;
static pthread_mutex_t g_service_lock = PTHREAD_MUTEX_INITIALIZER;

static bool service_syscall(ik_frame *f, int64_t num) {
    if (num != IK_CALL_REGISTER && num != IK_CALL_LOOKUP) return false;
    char name[64];
    strlcpy(name, guest_string(f->x[0]), sizeof name);
    pthread_mutex_lock(&g_service_lock);
    int found = -1;
    for (int i = 0; i < g_service_count; i++)
        if (strcmp(g_services[i].name, name) == 0) found = i;
    if (num == IK_CALL_LOOKUP) {
        done(f, found < 0 ? 0 : g_services[found].port);
    } else if (found >= 0 || g_service_count == 16) {
        done(f, 1);
    } else {
        strlcpy(g_services[g_service_count].name, name, sizeof g_services[0].name);
        g_services[g_service_count++].port = (uint32_t)f->x[1];
        done(f, 0);
    }
    pthread_mutex_unlock(&g_service_lock);
    ik_log("process %d %s service %s\n", P->number, num == IK_CALL_LOOKUP ? "looked up" : "offered", name);
    return true;
}


// ---- The part of launchd we implement: bootstrap check-in and look-up.
//
// libxpc sends an XPC dictionary in a Mach message with id 0x400000ce; launchd
// answers with id 0x20000000 and a dictionary {"port": <receive right>}. The
// layouts below were captured from a successful check-in on macOS 2026.
#define XPC_CHECK_IN 0x400000ceu
#define XPC_OFFER    0x40000325u // the same for connections between programs
#define XPC_HELLO    0x77303074u // the first message to a service: it brings the connection's port
#define XPC_LOOK_UP  0x400000cfu
#define XPC_FIND     0x40000324u // the same for connections between programs
// The options launchd creates the port of a domain with, seen on 23C55.
#define DOMAIN_PORT  0x24b3u
#define XPC_EVENT_LIST 0x40000193u // an event publisher's first request
#define XPC_EVENT_POLL 0x10000196u // sent without waiting; answered on news
#define XPC_REPLY    0x20000000u
#define XPC_MAGIC    0x40585043u // "CPX@"

typedef struct {
    mach_msg_header_t head;
    mach_msg_body_t body;
    mach_msg_port_descriptor_t port;
    uint32_t magic, version, type, length, count;
    char key[8];
    uint32_t value_type;
    // The kernel appends this to every received message. libxpc asks for the
    // audit token and only believes a reply that comes from pid 1.
    mach_msg_audit_trailer_t trailer;
} check_in_reply;

// A reply that did not fit the caller's buffer. The kernel then reports the size
// and the caller receives again with a larger one, so we do the same.
static _Thread_local struct { mach_port_t port; size_t size; uint8_t bytes[256]; } t_reply;

// `size` includes the trailer. Finishes the mach_msg2 call in `f`.
static void launchd_reply(ik_frame *f, mach_port_t local, void *reply, size_t size) {
    size_t room = (uint32_t)f->x[6];
    if (room >= size) {
        f->x[0] = copy_out(f->x[0], reply, size) ? 0 : 0x10004008 /* MACH_RCV_INVALID_DATA */;
        return;
    }
    t_reply.port = local;
    t_reply.size = size;
    memcpy(t_reply.bytes, reply, size);
    copy_out(f->x[0], reply, room < sizeof(mach_msg_header_t) ? room : sizeof(mach_msg_header_t));
    f->x[0] = 0x10004004; // MACH_RCV_TOO_LARGE
}

// The second receive of a reply kept back above.
static bool kept_reply(ik_frame *f) {
    if (!t_reply.port || (f->x[1] & 1) || (f->x[5] >> 32) != t_reply.port) return false;
    mach_port_t port = t_reply.port;
    t_reply.port = 0;
    launchd_reply(f, port, t_reply.bytes, t_reply.size);
    return true;
}

static void fill_trailer(mach_msg_audit_trailer_t *trailer) {
    trailer->msgh_trailer_type = MACH_MSG_TRAILER_FORMAT_0;
    trailer->msgh_trailer_size = sizeof *trailer;
    trailer->msgh_audit.val[5] = 1; // pid; user and group ids are 0
}

// {"rec_execcnt": <caller's pid version>, "req_pid": <caller>, "port": <send
// right>}, as launchd answers a look-up. libxpc checks the reply is meant for it.
static void look_up_reply(ik_frame *f, mach_port_t local, mach_port_t port) {
#pragma pack(push, 4)
    struct {
        mach_msg_header_t head;
        mach_msg_body_t body;
        mach_msg_port_descriptor_t port;
        uint32_t magic, version, type, length, count;
        char launches[12];
        uint32_t launches_type;
        uint64_t launches_value;
        char pid[8];
        uint32_t pid_type;
        uint64_t pid_value;
        char name[8];
        uint32_t right;
        mach_msg_audit_trailer_t trailer;
    } reply = { 0 };
#pragma pack(pop)
    _Static_assert(sizeof reply == 0x74 + sizeof(mach_msg_audit_trailer_t), "look-up reply layout");
    reply.head.msgh_bits = MACH_MSGH_BITS_COMPLEX | MACH_MSGH_BITS(0, MACH_MSG_TYPE_MOVE_SEND_ONCE);
    reply.head.msgh_size = 0x74;
    reply.head.msgh_local_port = local;
    reply.head.msgh_id = XPC_REPLY;
    reply.body.msgh_descriptor_count = 1;
    reply.port.name = port;
    reply.port.disposition = MACH_MSG_TYPE_MOVE_SEND;
    reply.port.type = MACH_MSG_PORT_DESCRIPTOR;
    reply.magic = XPC_MAGIC;
    reply.version = 5;
    reply.type = 0xF000;
    reply.length = 60;
    reply.count = 3;
    memcpy(reply.launches, "rec_execcnt", 12);
    reply.launches_type = reply.pid_type = 0x4000; // unsigned integers
    audit_token_t self = { { 0 } };
    mach_msg_type_number_t words = TASK_AUDIT_TOKEN_COUNT;
    task_info(mach_task_self(), TASK_AUDIT_TOKEN, (task_info_t)&self, &words);
    reply.launches_value = self.val[7];
    memcpy(reply.pid, "req_pid", 8);
    reply.pid_value = P->managed ? (uint64_t)P->pid : (uint64_t)getpid();
    memcpy(reply.name, "port", 5);
    reply.right = 0xD000; // mach send right
    fill_trailer(&reply.trailer);
    launchd_reply(f, local, &reply, sizeof reply);
}

// Reads the string stored under "name" in the request.
static bool service_name(const uint8_t *bytes, size_t size, char *name, size_t room) {
    static const uint8_t key[8] = { 'n', 'a', 'm', 'e', 0, 0, 0, 0 };
    for (size_t at = 0; at + 16 <= size; at += 4) {
        uint32_t type, length;
        if (memcmp(bytes + at, key, sizeof key) != 0) continue;
        memcpy(&type, bytes + at + 8, 4);
        memcpy(&length, bytes + at + 12, 4);
        if (type != 0x9000 /* string */ || length == 0 || length > room || length > size - at - 16) return false;
        memcpy(name, bytes + at + 16, length);
        name[length - 1] = 0;
        return true;
    }
    return false;
}

// Logging goes to the phone's own logd. Under launchd there is only a stand-in,
// and a program waits for logd's answer before it goes on.
extern kern_return_t bootstrap_look_up(mach_port_t, const char *, mach_port_t *);
extern mach_port_t bootstrap_port;

// On a thread of its own: asking replaces the calling thread's private reply
// port, and the guest's libraries have already noted that port down.
typedef struct { const char *name; mach_port_t port; } lookup;
static void *lookup_main(void *context) {
    lookup *l = context;
    if (bootstrap_look_up(bootstrap_port, l->name, &l->port) != KERN_SUCCESS) l->port = MACH_PORT_NULL;
    return NULL;
}

// What an XPC message says, as far as it is text: shows who a program waits for.
static _Thread_local bool t_asked_often; // the request at hand is for a name asked for again and again

// Lines for iOS's log come in thousands, most of them again and again: backboardd's alone
// made half a gigabyte in one run. Each is worth a few places in ours, whatever numbers are in it.
static bool said_often(const char *text) {
    static _Atomic uint32_t seen[8192]; // the upper half says which line, the lower how often
    if (!strstr(text, " entryData")) return false;
    const char *from = strchr(text, '/');
    uint32_t mixed = 2166136261u;
    for (const char *c = from ? from : text; *c; c++)
        if (*c < '0' || *c > '9') mixed = (mixed ^ (uint8_t)*c) * 16777619u;
    _Atomic uint32_t *place = &seen[mixed % 8192];
    const uint32_t mark = mixed & 0xFFFF0000u, was = *place;
    if ((was & 0xFFFF0000u) != mark) { *place = mark | 1; return false; }
    if ((was & 0xFFFF) >= 40) return true;
    *place = was + 1;
    return false;
}

static void log_request(uint64_t at, size_t size, uint32_t to, uint32_t id) {
    if (t_asked_often) { t_asked_often = false; return; }
    uint8_t bytes[1024];
    if (size > sizeof bytes) size = sizeof bytes;
    if (size < 40 || !copy_in(bytes, at, size)) return;
    size_t start = 0;
    const uint32_t magic = XPC_MAGIC;
    for (size_t i = 24; i + 8 <= size && i < 256 && !start; i += 4)
        if (memcmp(bytes + i, &magic, sizeof magic) == 0) start = i + 8;
    if (!start) return;
    char text[400];
    size_t n = 0;
    for (size_t i = start; i < size;) {
        uint32_t kind = 0;
        if (i % 4 == 0 && i + 8 <= size) memcpy(&kind, bytes + i, sizeof kind);
        bool wide = kind == 0x3000 || kind == 0x4000; // whole numbers; 0x2000 is yes or no
        if ((kind == 0x2000 || (wide && i + 12 <= size)) && n + 24 < sizeof text) {
            int64_t value = 0;
            memcpy(&value, bytes + i + 4, wide ? 8 : 4);
            n += (size_t)snprintf(text + n, sizeof text - n, "=%lld", (long long)value);
            i += wide ? 12 : 8;
            continue;
        }
        size_t run = 0;
        while (i + run < size && bytes[i + run] >= 0x20 && bytes[i + run] < 0x7F) run++;
        if (run >= 3 && n + run + 2 < sizeof text) {
            text[n++] = ' ';
            memcpy(text + n, bytes + i, run);
            n += run;
        }
        i += run + 1;
    }
    text[n] = 0;
    if (said_often(text)) return;
    const bool hushed = ik_hush(false); // this much is always worth knowing
    ik_log("  process %d says to 0x%x, id 0x%x:%s\n", P->number, to, id, text);
    ik_hush(hushed);
}

#define SERVICE_LIST "/System/Library/xpc/launchd.plist" // all of launchd's services, in one file

// The names that programs find services by, from iOS's own descriptions, and whether
// the program behind each is in Brew's folder. Filled in before launchd starts.
static void copy_text(CFTypeRef value, char *to, size_t room);
typedef struct { char *name; bool runs, job, own; } offered; // job: it is in the folder of LaunchDaemons, too; own: SpringBoard's
static offered *g_offered;
static size_t g_offered_count;

static int by_name(const void *a, const void *b) {
    const offered *one = a, *other = b;
    int order = strcmp(one->name, other->name);
    return order ? order : 2 * (other->runs - one->runs) + other->job - one->job; // one that runs comes first
}

static size_t g_offered_room;
static void offer(const char *name, const char *program, bool runs, bool job) {
    if (g_offered_count == g_offered_room) {
        offered *larger = realloc(g_offered, (g_offered_room + 4096) * sizeof *larger);
        if (!larger) return;
        g_offered = larger;
        g_offered_room += 4096;
    }
    char *copy = strdup(name);
    if (copy) g_offered[g_offered_count++] = (offered){ copy, runs, job, strcmp(strrchr(program, '/'), "/SpringBoard") == 0 };
}

// launchd's own list describes more services than that folder: those of frameworks and apps
// as well, such as the one behind the status bar. Descriptions lie a few levels deep in it.
static void offer_described(CFTypeRef value, int depth);
static void offer_each(const void *key, const void *value, void *context) {
    (void)key;
    offer_described(value, *(int *)context);
}
static void offer_described(CFTypeRef value, int depth) {
    if (!value || CFGetTypeID(value) != CFDictionaryGetTypeID()) return;
    CFDictionaryRef names = CFDictionaryGetValue(value, CFSTR("MachServices"));
    if (!names || CFGetTypeID(names) != CFDictionaryGetTypeID()) {
        if (depth) CFDictionaryApplyFunction(value, offer_each, &(int){ depth - 1 });
        return;
    }
    char program[256] = "", path[1100];
    CFArrayRef list = CFDictionaryGetValue(value, CFSTR("ProgramArguments"));
    copy_text(CFDictionaryGetValue(value, CFSTR("Program")), program, sizeof program);
    if (!program[0] && list && CFGetTypeID(list) == CFArrayGetTypeID() && CFArrayGetCount(list))
        copy_text(CFArrayGetValueAtIndex(list, 0), program, sizeof program);
    const char *slash = strrchr(g_main_path, '/');
    snprintf(path, sizeof path, "%.*s%s", (int)(slash ? slash + 1 - g_main_path : 0), g_main_path, program[0] == '/' ? strrchr(program, '/') + 1 : "");
    const bool runs = program[0] == '/' && access(path, R_OK) == 0 && (g_with_shell || strcmp(strrchr(program, '/'), "/SpringBoard") != 0);
    const CFIndex count = CFDictionaryGetCount(names);
    const void **keys = count ? calloc((size_t)count, sizeof *keys) : NULL;
    if (keys) CFDictionaryGetKeysAndValues(names, keys, NULL);
    for (CFIndex i = 0; keys && i < count; i++) {
        char name[256];
        copy_text(keys[i], name, sizeof name);
        if (name[0] && program[0] == '/') offer(name, program, runs, false);
    }
    free(keys);
}

static void list_offered(void) {
    DIR *folder = opendir("/System/Library/LaunchDaemons");
    const char *slash = strrchr(g_main_path, '/');
    size_t stem = slash ? (size_t)(slash + 1 - g_main_path) : 0;
    while (g_offered_count) free(g_offered[--g_offered_count].name);
    static uint8_t bytes[1u << 16];
    for (struct dirent *entry; folder && (entry = readdir(folder));) {
        char path[1100], program[256] = "";
        snprintf(path, sizeof path, "/System/Library/LaunchDaemons/%s", entry->d_name);
        int fd = strstr(entry->d_name, ".plist") ? open(path, O_RDONLY) : -1;
        ssize_t n = fd < 0 ? -1 : read(fd, bytes, sizeof bytes);
        if (fd >= 0) close(fd);
        if (n <= 0 || n == (ssize_t)sizeof bytes) continue;
        CFDataRef data = CFDataCreate(NULL, bytes, n);
        CFPropertyListRef plist = data ? CFPropertyListCreateWithData(NULL, data, kCFPropertyListImmutable, NULL, NULL) : NULL;
        CFDictionaryRef names = NULL;
        if (plist && CFGetTypeID(plist) == CFDictionaryGetTypeID()) {
            CFArrayRef list = CFDictionaryGetValue(plist, CFSTR("ProgramArguments"));
            copy_text(CFDictionaryGetValue(plist, CFSTR("Program")), program, sizeof program);
            if (!program[0] && list && CFGetTypeID(list) == CFArrayGetTypeID() && CFArrayGetCount(list))
                copy_text(CFArrayGetValueAtIndex(list, 0), program, sizeof program);
            names = CFDictionaryGetValue(plist, CFSTR("MachServices"));
            if (names && CFGetTypeID(names) != CFDictionaryGetTypeID()) names = NULL;
        }
        // A service that lists no names is found by its own.
        char label[256] = "";
        if (plist && CFGetTypeID(plist) == CFDictionaryGetTypeID() && !(names && CFDictionaryGetCount(names)))
            copy_text(CFDictionaryGetValue(plist, CFSTR("Label")), label, sizeof label);
        CFIndex more = names ? CFDictionaryGetCount(names) : 0;
        const void **keys = more ? calloc((size_t)more, sizeof *keys) : NULL;
        snprintf(path, sizeof path, "%.*s%s", (int)stem, g_main_path, program[0] == '/' ? strrchr(program, '/') + 1 : "");
        const bool runs = program[0] == '/' && access(path, R_OK) == 0 &&
                          (g_with_shell || strcmp(strrchr(program, '/'), "/SpringBoard") != 0);
        if (label[0] && program[0] == '/') offer(label, program, runs, true);
        if (keys && program[0] == '/') {
            CFDictionaryGetKeysAndValues(names, keys, NULL);
            for (CFIndex i = 0; i < more; i++) {
                char name[256];
                copy_text(keys[i], name, sizeof name);
                if (name[0]) offer(name, program, runs, true);
            }
        }
        free(keys);
        if (plist) CFRelease(plist);
        if (data) CFRelease(data);
    }
    if (folder) closedir(folder);
    const size_t jobs = g_offered_count;
    struct stat st;
    int whole = open(SERVICE_LIST, O_RDONLY);
    uint8_t *all = whole >= 0 && fstat(whole, &st) == 0 && st.st_size > 0 && st.st_size < 1 << 26 ? malloc((size_t)st.st_size) : NULL;
    if (all && pread(whole, all, (size_t)st.st_size, 0) == st.st_size) {
        CFDataRef data = CFDataCreateWithBytesNoCopy(NULL, all, st.st_size, kCFAllocatorNull);
        CFPropertyListRef plist = data ? CFPropertyListCreateWithData(NULL, data, kCFPropertyListImmutable, NULL, NULL) : NULL;
        offer_described(plist, 3);
        if (plist) CFRelease(plist);
        if (data) CFRelease(data);
    }
    free(all);
    if (whole >= 0) close(whole);
    ik_log("services: %zu names are described in the folder, %zu in launchd's list\n", jobs, g_offered_count - jobs);
    const size_t count = g_offered_count;
    if (count) qsort(g_offered, count, sizeof *g_offered, by_name);
    size_t kept = 0, run = 0;
    for (size_t i = 0; i < count; i++) {
        if (kept && strcmp(g_offered[kept - 1].name, g_offered[i].name) == 0) { free(g_offered[i].name); continue; }
        run += g_offered[i].runs;
        g_offered[kept++] = g_offered[i];
    }
    g_offered_count = kept;
    ik_log("services: iOS lists %zu names, programs in Brew's folder offer %zu of them\n", kept, run);
}

// The brightness service that the window server tells about its bright pictures (HDR), and
// asks around each frame. It is on the list of backboardd itself, but the part of it that
// would answer did not come up here: it needs a display whose brightness can be set, which
// there was none of before iokit.cpp had a backlight. So launchd hands out a port that nobody
// reads: each question waits for its five seconds to pass, and the picture waits with it.
// Once the phone's log shows that part running, this can go.
//
// Without the service, it is looked for again with every picture. So what launchd said the
// first time is kept, and the program that asked gets the same from Brew from then on.
#define BRIGHT_PICTURES "com.apple.libEDR.Notification"
static _Thread_local bool t_bright; // the last name this thread asked for was that one
static struct { _Atomic int state; int pid; uint32_t size; uint8_t bytes[256]; } g_refusal; // state: 1 being filled in, 2 there

static void keep_refusal(uint64_t at) {
    mach_msg_header_t head;
    mach_msg_audit_trailer_t trailer;
    if (atomic_load(&g_refusal.state) || !copy_in(&head, at, sizeof head) || head.msgh_id != XPC_REPLY ||
        (head.msgh_bits & MACH_MSGH_BITS_COMPLEX) || head.msgh_size < sizeof head || head.msgh_size > 256) return;
    const uint32_t end = (head.msgh_size + 3) & ~3u;
    if (!copy_in(&trailer, at + end, sizeof trailer) || trailer.msgh_trailer_size < sizeof trailer ||
        end + trailer.msgh_trailer_size > sizeof t_reply.bytes || trailer.msgh_audit.val[5] != 1) return;
    int none = 0;
    if (!atomic_compare_exchange_strong(&g_refusal.state, &none, 1)) return;
    g_refusal.pid = P->pid;
    g_refusal.size = end + trailer.msgh_trailer_size;
    const bool kept = copy_in(g_refusal.bytes, at, g_refusal.size);
    atomic_store(&g_refusal.state, kept ? 2 : 0);
    ik_log("  that answer is kept for the next times\n");
}

static bool refused_before(ik_frame *f) {
    uint8_t request[512];
    char name[64];
    const size_t size = (size_t)(f->x[2] >> 32);
    if (atomic_load(&g_refusal.state) != 2 || g_refusal.pid != P->pid || (f->x[1] & 0x100000003ull) != 3 ||
        size < sizeof(mach_msg_header_t) || size > sizeof request || !copy_in(request, f->x[0], size) ||
        !service_name(request, size, name, sizeof name) || strcmp(name, BRIGHT_PICTURES) != 0) return false;
    _Alignas(8) uint8_t answer[256];
    memcpy(answer, g_refusal.bytes, g_refusal.size);
    const mach_port_t local = (mach_port_t)(f->x[3] >> 32);
    ((mach_msg_header_t *)answer)->msgh_local_port = local;
    launchd_reply(f, local, answer, g_refusal.size);
    return true;
}

static const offered *find_offered(const char *name) {
    for (size_t low = 0, high = g_offered_count; low < high;) {
        const size_t middle = (low + high) / 2;
        const int order = strcmp(name, g_offered[middle].name);
        if (!order) return &g_offered[middle];
        if (order < 0) high = middle; else low = middle + 1;
    }
    return NULL;
}

// SpringBoard waits with its first thread for what fills the status bar, and does so in a turn
// on the queue on which the connection would learn that there is no such service. Refused, it
// waits forever. If the service quits instead, the kernel itself wakes the thread. (Its own
// description names these too, but it is systemstatusd that launchd starts for them.)
static bool quits_at_once(const char *name) {
    static const char stem[] = "com.apple.systemstatus";
    return strncmp(name, stem, sizeof stem - 1) == 0 && (!name[sizeof stem - 1] || name[sizeof stem - 1] == '.');
}

// Whether a program that looks for `name` would wait forever for an answer: the
// service is one of iOS's, and Brew has only a stand-in for it.
static bool is_unserved(const char *name) {
    if (strcmp(name, BRIGHT_PICTURES) == 0) return true;
    // Asked by backboardd and SpringBoard whether settings must be moved over from an older
    // iOS. Its job names no services, so the list does not have it. backboardd goes on to
    // SpringBoard once it is answered, so without that it may as well wait.
    if (g_with_shell && strcmp(name, "com.apple.datamigrator") == 0) return true;
    // Looked for by programs that carry on while there is no answer.
    static const char *const quiet[] = {
        "com.apple.FSEvents", "com.apple.distributed_notifications@1v3", "com.apple.nehelper",
        "com.apple.networkd_privileged", "com.apple.mobile.keybagd.UserManager.xpc",
        "com.apple.logd", "com.apple.logd.events", "com.apple.diagnosticd",
    };
    for (size_t i = 0; i < sizeof quiet / sizeof quiet[0]; i++) if (strcmp(name, quiet[i]) == 0) return false;
    if (P->shell && quits_at_once(name)) return false; // hang_up() sees to it
    // Should launchd's list not be readable:
    static const char *const known[] = {
        "com.apple.posterboardservices.services", "com.apple.coremedia.cameraviewfinder", "com.apple.assistant.domain.system.service",
    };
    for (size_t i = 0; P->shell && i < sizeof known / sizeof known[0]; i++) if (strcmp(name, known[i]) == 0) return true;
    // What only launchd's list has is refused to SpringBoard. The others have always asked for
    // it and got on.
    const offered *found = find_offered(name);
    return found && !found->runs && (found->job || P->shell);
}

// Ends the waits of SpringBoard's threads that nobody is ever going to end: for a service that
// no program in here offers. launchd keeps what is sent to it for a program that is only a
// stand-in. Thrown away, the connection's port goes with it, and libxpc takes that for a
// service that has quit, which Apple's programs are used to. The next time it goes faster.
#define PATIENCE 8000000000ull // ns
#define NO_PATIENCE 150000000ull
static void drop_message(mach_msg_header_t *message) {
    if (message->msgh_bits & MACH_MSGH_BITS_COMPLEX) {
        const mach_msg_body_t *body = (const mach_msg_body_t *)(message + 1);
        uint8_t *at = (uint8_t *)(body + 1);
        for (mach_msg_size_t i = 0; i < body->msgh_descriptor_count; i++) {
            mach_msg_port_descriptor_t *one = (mach_msg_port_descriptor_t *)at;
            if (one->type == MACH_MSG_PORT_DESCRIPTOR && one->disposition == MACH_MSG_TYPE_PORT_RECEIVE && one->name) {
                // A guarded one ends the program that gives it back without its guard.
                mach_port_guard_info_t guard = { 0 };
                mach_msg_type_number_t words = MACH_PORT_GUARD_INFO_COUNT;
                if (mach_port_get_attributes(mach_task_self(), one->name, MACH_PORT_GUARD_INFO, (mach_port_info_t)&guard, &words) == KERN_SUCCESS &&
                    guard.mpgi_guard) mach_port_destruct(mach_task_self(), one->name, 0, guard.mpgi_guard);
                else mach_port_mod_refs(mach_task_self(), one->name, MACH_PORT_RIGHT_RECEIVE, -1);
                one->name = MACH_PORT_NULL;
            }
            at += one->type == MACH_MSG_PORT_DESCRIPTOR ? sizeof(mach_msg_port_descriptor_t) : sizeof(mach_msg_ool_descriptor_t);
        }
    }
    mach_msg_destroy(message);
}

// The other way, for a thread whose question is not to be found: how libdispatch waits for an
// answer shows in the options. A right to answer that is given back unused ends the wait.
static void wake(int place, uint64_t since, uint64_t now) {
    static uint64_t woken[512]; // the wait that was ended last, by when it began
    const whereabouts *w = &g_whereabouts[place];
    if (now - since < PATIENCE || woken[place] == since || (w->x[1] & 0xFFFF & ~0x4000u) != 0x20e) return;
    const mach_port_t answers = (mach_port_t)(w->x[5] >> 32);
    mach_port_t right = MACH_PORT_NULL;
    mach_msg_type_name_t kind = 0;
    mach_port_type_t type = 0;
    if (!answers || mach_port_type(mach_task_self(), answers, &type) != KERN_SUCCESS || !(type & MACH_PORT_TYPE_RECEIVE) ||
        !w->inside || w->since != since) return;
    woken[place] = since;
    const kern_return_t kr = mach_port_extract_right(mach_task_self(), answers, MACH_MSG_TYPE_MAKE_SEND_ONCE, &right, &kind);
    if (kr == KERN_SUCCESS) mach_port_deallocate(mach_task_self(), right);
    ik_log("#### SpringBoard waited %.0f s for an answer that cannot come: Brew woke it (%d)\n", (double)(now - since) / 1e9, kr);
}

static void hang_up(void) {
    static union { mach_msg_header_t head; uint8_t bytes[1u << 16]; } message; // one thread only
    const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    for (int i = 0; i < 512; i++) {
        const whereabouts *w = &g_whereabouts[i];
        const uint64_t since = w->since;
        if (!w->taken || !w->inside || w->call != -47 || !since || now < since || now - since < NO_PATIENCE ||
            w->number < 2 || w->number > g_process_count || !g_processes[w->number - 1]->shell) continue;
        const handed_out *to = find_given((uint32_t)w->x[3]);
        if (!to && !(uint32_t)w->x[3]) wake(i, since, now); // the question was never sent, as its connection failed before
        if (!to || is_listed(&g_offering, to->name)) continue;
        if (now - since < PATIENCE && !quits_at_once(to->name) && !is_listed(&g_hung_up, to->name)) continue;
        const offered *described = find_offered(to->name);
        if (described && described->runs && !described->own) continue; // it takes its time to start
        const mach_port_t service = to->service;
        mach_port_type_t type = 0;
        if (mach_port_type(mach_task_self(), service, &type) != KERN_SUCCESS || !(type & MACH_PORT_TYPE_RECEIVE)) continue;
        int thrown = 0;
        for (kern_return_t kr = KERN_SUCCESS; thrown < 500; thrown++) {
            kr = mach_msg(&message.head, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof message, service, 0, MACH_PORT_NULL);
            if (kr == MACH_MSG_SUCCESS) drop_message(&message.head);
            else if (kr != MACH_RCV_TOO_LARGE) break; // those are gone already
        }
        if (!thrown) { wake(i, since, now); continue; }
        ik_log("#### SpringBoard waited %.1f s for %s, which no program in Brew offers: Brew hung up (%d messages)\n",
               (double)(now - since) / 1e9, to->name, thrown);
        add_name(&g_hung_up, to->name);
    }
}

// A stand-in never answers. So for a service that Brew does not run, launchd is asked
// for a name it does not know instead, and says so itself. Returns where in the
// request the name ends.
static uint64_t unserved_name(uint64_t at, size_t size) {
    static const uint8_t key[8] = { 'n', 'a', 'm', 'e', 0, 0, 0, 0 };
    uint8_t bytes[512];
    if (size > sizeof bytes || !copy_in(bytes, at, size)) return 0;
    for (size_t i = 0; i + 16 < size; i += 4) {
        if (memcmp(bytes + i, key, sizeof key) != 0) continue;
        const char *found = (const char *)bytes + i + 16;
        size_t length = strnlen(found, size - i - 16);
        char name[256];
        if (!length || length >= sizeof name || length == size - i - 16) return 0;
        memcpy(name, found, length + 1);
        t_bright = strcmp(name, BRIGHT_PICTURES) == 0;
        if (!is_unserved(name)) return 0;
        // backboardd asks for Face ID's service a hundred times a second.
        static struct { char name[64]; int times; } asked[64]; // under no lock: a lost count does no harm
        int at_name = 0;
        while (at_name < 63 && asked[at_name].name[0] && strncmp(asked[at_name].name, name, 63) != 0) at_name++;
        strlcpy(asked[at_name].name, name, sizeof asked[0].name);
        const int times = ++asked[at_name].times;
        t_asked_often = times > 20;
        const bool hushed = ik_hush(times > 20);
        ik_log("  %s is not offered here%s\n", name, times == 20 ? " (asked 20 times; no longer logged)" : "");
        ik_hush(hushed);
        if (times > 20 && P->managed && !t_bright) usleep(50000); // so that asking does not keep the phone busy
        return at + i + 16 + length - 1;
    }
    return 0;
}

static bool lent_service(ik_frame *f, uint64_t into) { // `into`: where the answer goes, if not over the question
    uint8_t request[512];
    mach_msg_header_t header;
    char name[64];
    size_t size = (size_t)(f->x[2] >> 32);
    if (size < sizeof header || size > sizeof request || !copy_in(request, f->x[0], size) ||
        !service_name(request, size, name, sizeof name)) return false;
    ik_log("  process %d (%d) looks for %s\n", P->number, P->pid, name);
    if (strncmp(name, "com.apple.logd", 14) != 0 && strncmp(name, "com.apple.diagnosticd", 21) != 0) return false;
    for (int i = 0; i < g_process_count; i++) // unless logd itself runs here
        if (strstr(g_processes[i]->exec_path, "/logd") && !g_processes[i]->finished) return false;
    lookup asked = { name, MACH_PORT_NULL };
    pthread_t helper;
    if (pthread_create(&helper, NULL, lookup_main, &asked) == 0) pthread_join(helper, NULL);
    mach_port_t port = asked.port;
    if (!port) {
        ik_log("  iOS does not offer it\n");
        return false;
    }
    ik_log("  lent by iOS, port 0x%x\n", port);
    if (into) f->x[0] = into;
    look_up_reply(f, (mach_port_t)(f->x[3] >> 32), port);
    return true;
}

// Where a whole number is stored under `key` in a request or an answer, or 0.
static uint64_t number_at(uint64_t message, size_t size, const char key[8]) {
    uint8_t bytes[512];
    const uint32_t number = 0x4000;
    if (size > sizeof bytes) size = sizeof bytes;
    if (size < 40 || !copy_in(bytes, message, size)) return 0;
    for (size_t i = 24; i + 20 <= size; i += 4)
        if (memcmp(bytes + i, key, 8) == 0 && memcmp(bytes + i + 8, &number, 4) == 0) return message + i + 12;
    return 0;
}

// Metal has its shaders compiled by a service that belongs to the framework, one for each
// app. iOS runs Brew's own (main.m has it started), and the guests may use that: the
// question goes to iOS's launchd, about Brew instead of the guest. Returns where the guest's
// number was replaced.
static uint64_t lend_compiler(uint64_t message, size_t size, uint64_t *guest) {
    static const uint8_t key[8] = { 'h', 'a', 'n', 'd', 'l', 'e', 0, 0 };
    uint8_t bytes[512];
    char name[64];
    if (g_remote.on_file || size < 40 || size > sizeof bytes || !copy_in(bytes, message, size) ||
        !service_name(bytes, size, name, sizeof name) || strcmp(name, "com.apple.MTLCompilerService") != 0) return 0;
    uint64_t at = number_at(message, size, (const char *)key), brew = (uint64_t)getpid();
    if (!at || !copy_in(guest, at, sizeof *guest) || *guest != (uint64_t)P->pid || !copy_out(at, &brew, sizeof brew)) return 0;
    const bool hushed = ik_hush(false);
    ik_log("  process %d is lent iOS's shader compiler\n", P->number);
    ik_hush(hushed);
    return at;
}

// Whether this asks for the service that shows log lines as they are written. While somebody
// follows the phone's log, iOS has every program send it each line and wait if it is slow. So
// iOS's own is lent: a stand-in's port fills up after a few lines, and then nobody gets on.
static bool wants_log_viewer(uint64_t message, size_t size) {
    uint8_t bytes[512];
    char name[64];
    if (size < 40 || size > sizeof bytes || !copy_in(bytes, message, size) || !service_name(bytes, size, name, sizeof name) ||
        strcmp(name, "com.apple.diagnosticd") != 0) return false;
    ik_log("  process %d is lent iOS's log viewer\n", P->number);
    return true;
}

// Guest services never reach the real launchd: we give each its own port. A
// look-up of a name no guest offers is left to the real one, which applies the
// app's own sandbox to it.
static bool launchd_answers(ik_frame *f, uint32_t id) {
    uint64_t message = f->x[0];
    size_t send_size = (size_t)(f->x[2] >> 32);
    uint8_t request[512];
    mach_msg_header_t header;
    char name[64];
    if (send_size < sizeof header || send_size > sizeof request || !copy_in(request, message, send_size))
        return false;
    memcpy(&header, request, sizeof header);
    if (id == XPC_EVENT_POLL) { // "tell me about new subscribers": there are none
        ik_log("launchd: process %d waits for event subscribers\n", P->number);
        f->x[0] = 0;
        return true;
    }
    if (id == XPC_EVENT_LIST) { // the subscribers so far
        // {"events": [], "initial-load-completed": true}, the keys libxpc reads.
        struct {
            mach_msg_header_t head;
            uint32_t magic, version, type, length, count;
            char events[8];
            uint32_t array, array_length, array_count;
            char loaded[24];
            uint32_t boolean, value;
            mach_msg_audit_trailer_t trailer;
        } none = { 0 };
        none.head.msgh_bits = MACH_MSGH_BITS(0, MACH_MSG_TYPE_MOVE_SEND_ONCE);
        none.head.msgh_size = offsetof(typeof(none), trailer);
        none.head.msgh_local_port = header.msgh_local_port;
        none.head.msgh_id = XPC_REPLY;
        none.magic = XPC_MAGIC;
        none.version = 5;
        none.type = 0xF000;
        none.length = offsetof(typeof(none), trailer) - offsetof(typeof(none), count);
        none.count = 2;
        memcpy(none.events, "events", 7);
        none.array = 0xE000;
        none.array_length = 4;
        memcpy(none.loaded, "initial-load-completed", 23);
        none.boolean = 0x2000;
        none.value = 1;
        fill_trailer(&none.trailer);
        ik_log("launchd: process %d publishes events, no subscribers\n", P->number);
        launchd_reply(f, header.msgh_local_port, &none, sizeof none);
        return true;
    }
    if (!service_name(request, send_size, name, sizeof name)) return false;
    bool look_up = (uint32_t)header.msgh_id == XPC_LOOK_UP;

    mach_port_t port = MACH_PORT_NULL;
    if (look_up) {
        pthread_mutex_lock(&g_service_lock);
        for (int i = 0; i < g_service_count; i++)
            if (strcmp(g_services[i].name, name) == 0) port = g_services[i].port;
        pthread_mutex_unlock(&g_service_lock);
        ik_log("launchd: process %d looked up %s: %s\n", P->number, name, port ? "ours" : "not ours, asking iOS");
        // Every guest shares one port space, so a right is one more reference.
        if (!port || mach_port_mod_refs(mach_task_self(), port, MACH_PORT_RIGHT_SEND, 1) != KERN_SUCCESS)
            return false;
        look_up_reply(f, header.msgh_local_port, port);
        return true;
    } else {
        if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port) != KERN_SUCCESS ||
            mach_port_insert_right(mach_task_self(), port, port, MACH_MSG_TYPE_MAKE_SEND) != KERN_SUCCESS)
            return false;
        pthread_mutex_lock(&g_service_lock);
        if (g_service_count < 16) {
            strlcpy(g_services[g_service_count].name, name, sizeof g_services[0].name);
            g_services[g_service_count++].port = port;
        }
        pthread_mutex_unlock(&g_service_lock);
    }

    check_in_reply reply = { 0 };
    reply.head.msgh_bits = MACH_MSGH_BITS_COMPLEX | MACH_MSGH_BITS(0, MACH_MSG_TYPE_MOVE_SEND_ONCE);
    reply.head.msgh_size = offsetof(check_in_reply, trailer);
    reply.head.msgh_local_port = header.msgh_local_port;
    reply.head.msgh_id = XPC_REPLY;
    reply.body.msgh_descriptor_count = 1;
    reply.port.name = port;
    reply.port.disposition = MACH_MSG_TYPE_MOVE_RECEIVE;
    reply.port.type = MACH_MSG_PORT_DESCRIPTOR;
    reply.magic = XPC_MAGIC;
    reply.version = 5;
    reply.type = 0xF000; // dictionary
    reply.length = 16;   // bytes following this field
    reply.count = 1;
    memcpy(reply.key, "port", 5);
    reply.value_type = 0x15000; // mach receive right
    fill_trailer(&reply.trailer);
    launchd_reply(f, header.msgh_local_port, &reply, sizeof reply);
    ik_log("launchd: process %d checked in %s\n", P->number, name);
    return true;
}

static void handle_syscall(ik_frame *f);
static void spawn(ik_frame *f, uint64_t pid_out, uint64_t path_at, uint64_t desc_at, uint64_t argv_at);

// The log is for finding out where a program stops. A service can make tens of thousands
// of file calls (lsd does, to get to know every app), and logging them all only slows it.
static int log_limit(void) { return g_with_shell ? 2 * MAX_CALLS : MAX_CALLS; }
static bool too_much_to_log(int64_t num) {
    if (!P->managed) return false;
    const int calls = ++P->calls;
    if (calls == FILE_CALLS) ik_log("[%d] %s: its file calls are not logged from here\n", P->number, P->exec_path);
    if (calls % 20000 == 0) { ik_hush(false); ik_log("[%d] %s: %d calls so far\n", P->number, P->exec_path, calls); }
    if (g_with_shell && !P->shell && calls > (strstr(P->exec_path, "/backboardd") ? 12000 : 2500)) return true; // it needs the room
    if (g_calls > log_limit()) return true;
    if (calls < FILE_CALLS) return false;
    switch (num) {
    case 3: case 5: case 6: case 33: case 58: case 73: case 74: case 153: case 189: case 190: case 197: case 199:
    case 220: case 234: case 235: case 242: case 322: case 338: case 339: case 340: case 344: case 345: case 346:
    case 347: case 396: case 398: case 399: case 414: case 461: case 463: case 464: case 466: case 469: case 470:
    case 24: case 25: case 202: case 286: case 327: // and what goes with them: whose files, how to open them
        return true;
    default:
        return false;
    }
}

static void guest_syscall(ik_frame *f);

static void dyld_syscall(ik_frame *f) {
    if ((uint32_t)f->x[16] == PLATFORM) { guest_syscall(f); return; }
    const bool hushed = ik_hush(too_much_to_log((int32_t)f->x[16]));
    whereabouts *me = P->managed ? my_whereabouts() : NULL;
    if (me) {
        me->since = 0; // not to be read while it changes
        me->number = P->number;
        me->call = (int32_t)f->x[16];
        memcpy(me->x, f->x, sizeof me->x);
        me->lr = f->lr;
        me->fp = t_guest_fp ? t_guest_fp : (uint64_t)__builtin_frame_address(0);
        me->inside = true;
        me->since = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    }
    t_guest_fp = 0;
    guest_syscall(f);
    if (me) {
        const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        const int64_t kind = me->call >= 0 ? me->call : UNIX_CALLS - me->call;
        if (kind < CALL_KINDS && (me->call < 0 || me->call < UNIX_CALLS) && !may_wait(me->call)) {
            P->times[kind]++;
            P->spent[kind] += now - me->since;
        }
        me->draws = me->draws || ik_draws_here();
        if (me->draws) note_drawing(me, f->x[0], me->since, now);
        me->inside = false;
        me->since = now;
    }
    ik_hush(hushed);
}

static void guest_syscall(ik_frame *f) {
    int64_t num = (int32_t)f->x[16];
    if ((uint32_t)f->x[16] != PLATFORM) {
        if (display_syscall(f, num) || service_syscall(f, num) || thread_syscall(f, num)) return;
        // Calls that may wait, or that leave the guest, run without the lock.
        if (num == -31 || num == -47 || (num <= -36 && num >= -38) || num == 1 || num == 520 || num == 521) {
            handle_syscall(f);
            return;
        }
    }
    pthread_mutex_lock(&g_syscall_lock);
    t_locked = true;
    int quiet = g_quiet;
    const uint64_t first = f->x[0], second = f->x[1];
    handle_syscall(f);
    // Services seldom say which file operation went wrong, so the log does.
    if ((f->nzcv & IK_CARRY) && num > 0 && g_quiet == quiet && P->managed && !P->first_process)
        ik_log("  failed: %s\n", strerror((int)f->x[0]));
    const int error = (f->nzcv & IK_CARRY) && num > 0 && P->managed && !P->first_process ? (int)f->x[0] : 0;
    if ((error == ENOSPC || error == EIO || error == EBADF || error == EPERM || error == EACCES || error == EMFILE ||
         error == EINVAL || error == ENOSYS) && num != 75 && num != 202 && num != 381 && num != 169 && num != 170 && P->troubles < 200) {
        const bool hushed = ik_hush(false);
        const char *path = fd_path(first); // an open file, or a name in one of the first two places
        if (!path && first > 4096 && *(path = guest_string(first)) != '/') path = NULL;
        if (!path && second > 4096 && *(path = guest_string(second)) != '/') path = NULL;
        P->troubles++;
        ik_log("[%d] trouble: call %lld (0x%llx, 0x%llx) %s: %s\n", P->number, (long long)num, (unsigned long long)first,
               (unsigned long long)second, path ? path : "", strerror(error));
        ik_hush(hushed);
    }
    t_locked = false;
    pthread_mutex_unlock(&g_syscall_lock);
}

// ---- Code signatures. iOS tells services who a caller is and what Apple allows it
// from the signature of its program. The guest's programs are files of ours, so the
// kernel only knows the app; the answers are read from the files instead.
static uint32_t big_endian(const uint8_t *at) {
    return (uint32_t)at[0] << 24 | (uint32_t)at[1] << 16 | (uint32_t)at[2] << 8 | at[3];
}

static void read_signature(const char *file, sh_member *m) {
    int fd = open(file, O_RDONLY);
    if (fd < 0) return;
    uint32_t head[8]; // struct mach_header_64
    if (pread(fd, head, sizeof head, 0) == sizeof head && head[0] == 0xFEEDFACF && head[5] < 65536) {
        uint8_t *commands = malloc(head[5]);
        if (commands && pread(fd, commands, head[5], sizeof head) == (ssize_t)head[5])
            for (uint32_t at = 0, i = 0; i < head[4] && at + 16 <= head[5]; i++) {
                uint32_t command[4]; // kind, size, file offset, length
                memcpy(command, commands + at, sizeof command);
                if (command[1] < 8) break;
                at += command[1];
                if (command[0] != 0x1D /* LC_CODE_SIGNATURE */) continue;
                if (command[3] < 12 || command[3] > sizeof m->signature)
                    ik_log("  signature of %s is too large: %u bytes\n", file, command[3]);
                else if (pread(fd, m->signature, command[3], command[2]) == (ssize_t)command[3] &&
                         big_endian(m->signature) == 0xFADE0CC0) m->signature_size = command[3];
                break;
            }
        free(commands);
    }
    close(fd);
}

// Makes a program known to all of Brew's processes.
static void enroll(const process *p, int real) {
    sh_member *m = sh_add_member(S, p->pid);
    if (!m) { ik_log("  too many programs to keep track of\n"); return; }
    m->real = real;
    m->number = p->number;
    m->uid = p->uid;
    m->persona = p->persona;
    m->persona_type = p->persona_type;
    strlcpy(m->path, p->exec_path, sizeof m->path);
    read_signature(p->main_path, m);
}

// One part, with its own magic and length first: 0 code directory, 5 permissions
// as text, 7 permissions in binary. NULL if there is none.
static const uint8_t *signature_part(const sh_member *p, uint32_t kind) {
    const uint8_t *all = p->signature;
    size_t size = p->signature_size;
    if (size < 12) return NULL;
    uint32_t count = big_endian(all + 8);
    for (uint32_t i = 0; i < count && 12 + 8 * (size_t)(i + 1) <= size; i++) {
        uint32_t at = big_endian(all + 12 + 8 * i + 4);
        if (big_endian(all + 12 + 8 * i) != kind || at > size - 8) continue;
        uint32_t length = big_endian(all + at + 4);
        return length >= 8 && length <= size - at ? all + at : NULL;
    }
    return NULL;
}

// The identity or the team, as csops gives them: type 0, length, text.
static const uint8_t *signed_name(const sh_member *p, bool team, uint8_t *to, size_t room) {
    const uint8_t *code = signature_part(p, 0);
    if (!code) return NULL;
    uint32_t length = big_endian(code + 4), version = length >= 52 ? big_endian(code + 8) : 0;
    uint32_t at = team ? (version >= 0x20200 ? big_endian(code + 48) : 0) : length >= 24 ? big_endian(code + 20) : 0;
    if (!at || at >= length) return NULL;
    size_t n = strnlen((const char *)code + at, length - at);
    if (8 + n + 1 > room) return NULL;
    memset(to, 0, room);
    memcpy(to + 8, code + at, n);
    to[7] = (uint8_t)(8 + n + 1);
    to[6] = (uint8_t)((8 + n + 1) >> 8);
    return to;
}

// A path given relative to an open folder, as the calls ending in "at" take it.
static const char *path_at(uint64_t folder, uint64_t at) {
    static char full[1024];
    const char *rel = guest_string(at), *dir = fd_path(folder);
    if (rel[0] == '/' || !dir) strlcpy(full, rel, sizeof full);
    else snprintf(full, sizeof full, "%s%s%s", dir, strcmp(dir, "/") ? "/" : "", rel);
    return full;
}

static void guest_pwrite(ik_frame *f, uint64_t fd, uint64_t from, uint64_t size, uint64_t at) {
    moved_or_failed(f, write_file(fd, from, size, (int64_t)at));
}

// The log looks at the first part; what is no file is a place for messages.
static void guest_write_all(ik_frame *f, uint64_t fd, uint64_t from, uint64_t size) {
    const size_t len = size < sizeof g_bytes ? (size_t)size : sizeof g_bytes;
    if (len && !copy_in(g_bytes, from, len)) { fail(f, EFAULT); return; }
    guest_write(f, fd, g_bytes, len);
    if ((f->nzcv & IK_CARRY) || len == size || f->x[0] != len || !owns_fd(fd) || !is_data(fd_path(fd))) return;
    const int64_t more = write_file(fd, from + len, size - len, -1);
    if (more > 0) done(f, len + (uint64_t)more);
}

static bool keep_fd(int fd, const char *path) {
    if (g_fd_count == MAX_FDS) { close(fd); return false; }
    strlcpy(g_fd_paths[g_fd_count], path, sizeof g_fd_paths[0]);
    P->fd_inherited[g_fd_count] = false;
    g_fds[g_fd_count++] = fd;
    return true;
}

// Found by reading which calls SpringBoard's start leads to, before it ever made them.
static bool more_calls(ik_frame *f, int64_t num) {
    uint64_t a = f->x[0], b = f->x[1], c = f->x[2], d = f->x[3], kept[3];
    switch (num) {
    case 65: case 405: // msync(address, size, flags)
        if (msync((void *)a, (size_t)b, (int)c)) fail(f, errno); else done(f, 0);
        return true;
    case 154: case 415: guest_pwrite(f, a, b, c, d); return true;
    case 486: guest_pwrite(f, a, c, d, f->x[4]); return true; // guarded_pwrite_np: its guard comes second
    case 485: guest_write_all(f, a, c, d); return true; // guarded_write_np(fd, guard, bytes, size)
    case 120: case 411: case 540: case 542: case 541: case 543: { // readv, preadv, pwritev(fd, parts, count, offset)
        const bool writes = num == 541 || num == 543, placed = num >= 540;
        if (is_pipe(a)) return false;
        if (!c || c > 1024) { fail(f, EINVAL); return true; }
        int64_t moved = 0;
        for (uint64_t i = 0; i < c; i++) {
            struct { uint64_t at, size; } part;
            if (!copy_in(&part, b + i * sizeof part, sizeof part)) { fail(f, EFAULT); return true; }
            const int64_t offset = placed ? (int64_t)d + moved : -1;
            const int64_t n = writes ? write_file(a, part.at, part.size, offset) : read_file(a, part.at, part.size, offset);
            if (n < 0 && !moved) { fail(f, (int)-n); return true; }
            if (n > 0) moved += n;
            if (n < 0 || (uint64_t)n < part.size) break;
        }
        done(f, (uint64_t)moved);
        return true;
    }
    case 191: case 192: { // pathconf(path, what), fpathconf(fd, what)
        const char *path = num == 191 ? guest_string(a) : NULL, *real = path ? host_path(path) : NULL;
        ik_log("  path: %s, what %d\n", path ? path : "?", (int)b);
        if (num == 192 && !owns_fd(a)) { fail(f, EBADF); return true; }
        errno = 0;
        long n = num == 192 ? fpathconf((int)a, (int)b) : real ? pathconf(real, (int)b) : -1;
        if (n < 0) { errno = 0; n = pathconf("/", (int)b); } // the limits are the same everywhere
        if (n < 0 && errno) fail(f, errno); else done(f, (uint64_t)n);
        return true;
    }
    case 218: guest_open(f, path_at(a, b), (int)c, (int)f->x[5]); return true;     // openat_dprotected_np
    case 484: guest_open(f, guest_string(a), (int)d, (int)f->x[6]); return true;   // guarded_open_dprotected_np
    case 135: { // socketpair(domain, type, protocol, *two)
        int ends[2];
        if (g_fd_count + 2 > MAX_FDS || socketpair((int)a, (int)b, (int)c, ends)) { fail(f, EMFILE); return true; }
        if (!copy_out(d, ends, sizeof ends)) { close(ends[0]); close(ends[1]); fail(f, EFAULT); return true; }
        keep_fd(ends[0], "pipe"); // it is read and written like one
        keep_fd(ends[1], "pipe");
        done(f, 0);
        return true;
    }
    case 268: { // sem_open(name, flags, mode, value)
        const char *name = guest_string(a);
        named_semaphore *it = NULL, *unused = NULL;
        ik_log("  semaphore %s, flags 0x%x\n", name, (int)b);
        for (int i = 0; i < 32; i++) {
            if (!g_semaphores[i].count) unused = unused ? unused : &g_semaphores[i];
            else if (strncmp(g_semaphores[i].name, name, sizeof it->name - 1) == 0) it = &g_semaphores[i];
        }
        if (it && (b & O_CREAT) && (b & O_EXCL)) { fail(f, EEXIST); return true; }
        if (!it && !(b & O_CREAT)) { fail(f, ENOENT); return true; }
        if (!it && !unused) { fail(f, ENOSPC); return true; }
        if (!it) {
            it = unused;
            strlcpy(it->name, name, sizeof it->name);
            it->count = dispatch_semaphore_create(0); // one made with more may not be freed with less
            for (uint64_t i = 0; i < d && i < 1000; i++) dispatch_semaphore_signal(it->count);
        }
        done(f, (uint64_t)it);
        return true;
    }
    case 269: if (semaphore_at(a)) done(f, 0); else fail(f, EINVAL); return true; // sem_close: others may have it
    case 270: { // sem_unlink(name)
        const char *name = guest_string(a);
        for (int i = 0; i < 32; i++) {
            if (!g_semaphores[i].count || strncmp(g_semaphores[i].name, name, sizeof g_semaphores[i].name - 1) != 0) continue;
            snprintf(g_semaphores[i].name, sizeof g_semaphores[i].name, "(gone %d)", i); // whoever has it may go on
            done(f, 0);
            return true;
        }
        fail(f, ENOENT);
        return true;
    }
    case 272: case 273: { // sem_trywait, sem_post
        named_semaphore *it = semaphore_at(a);
        if (!it) { fail(f, EINVAL); return true; }
        if (num == 273) dispatch_semaphore_signal(it->count);
        else if (dispatch_semaphore_wait(it->count, DISPATCH_TIME_NOW)) { fail(f, EAGAIN); return true; }
        done(f, 0);
        return true;
    }
    case 430: { // fileport_makeport(fd, *port): an open file, to be sent to another program
        mach_port_name_t port = MACH_PORT_NULL;
        uint64_t args[8] = { a, (uint64_t)&port };
        bool failed;
        if (!owns_fd(a)) { fail(f, EBADF); return true; }
        uint64_t result = raw_syscall(430, args, &failed);
        ik_log("  %s as port 0x%x\n", fd_path(a), port);
        if (failed) fail(f, (int)result); else if (!copy_out(b, &port, sizeof port)) fail(f, EFAULT); else done(f, 0);
        return true;
    }
    case 431: { // fileport_makefd(port)
        uint64_t args[8] = { a };
        bool failed;
        char real[1024] = "";
        uint64_t result = raw_syscall(431, args, &failed);
        if (failed) { fail(f, (int)result); return true; }
        if (fcntl((int)result, F_GETPATH, real) < 0) strlcpy(real, "pipe", sizeof real);
        const char *ours = strstr(real, "/data/private/var/"), *data = strstr(real, "/data/"); // whichever process opened it
        const char *path = ours ? ours + 5 : data ? data : real;
        ik_log("  port 0x%x is %s\n", (uint32_t)a, path);
        if (keep_fd((int)result, path)) done(f, result); else fail(f, EMFILE);
        return true;
    }
    case 499: { // work_interval_ctl(operation, id, details, size): which threads work on one picture
        static uint64_t next = 0x7000000000000000ull;
        uint8_t details[256];
        if (P->managed && strstr(P->exec_path, "/backboardd")) return false; // draws smoothly as it is
        if (d > sizeof details) { fail(f, EINVAL); return true; }
        if (d && !copy_in(details, c, (size_t)d)) { fail(f, EFAULT); return true; }
        uint64_t args[8] = { a, b, d ? (uint64_t)details : 0, d };
        bool failed = b >= 0x7000000000000000ull;
        uint64_t result = failed ? 0 : raw_syscall(499, args, &failed);
        // iOS gives some kinds only to its own programs. They just help it to plan, but
        // UIKit ends a program that cannot have one.
        uint32_t wanted = 0;
        if (a == 4 && d == 16) memcpy(&wanted, details + 12, sizeof wanted);
        if (failed && a == 4 && d == 16 && !(wanted & 1 /* others may join: needs a port */)) {
            ik_log("  a work interval of kind 0x%x: iOS says %s, so one that does nothing\n", wanted, strerror((int)result));
            memcpy(details, &next, sizeof next);
            memset(details + 8, 0, 4);
            next++;
        } else if (failed && b < 0x7000000000000000ull) { fail(f, (int)result); return true; }
        if (d && !copy_out(c, details, (size_t)d)) fail(f, EFAULT); else done(f, failed ? 0 : result);
        return true;
    }
    case 178: case 179: case 180: done(f, 0); return true; // kdebug_trace and relatives: nobody records it
    case 79: { // getgroups(room, *list)
        const gid_t group = P->managed ? P->uid : 501;
        if (a && !copy_out(b, &group, sizeof group)) fail(f, EFAULT); else done(f, 1);
        return true;
    }
    case 534: done(f, 1ull << 30); return true; // memorystatus_available_memory: a gigabyte
    case 545: // proc_info_extended_id(callnum, pid, flavor, flags, id, arg, buffer, size): as proc_info
        if (!P->managed) return false;
        memcpy(kept, f->x + 3, sizeof kept);
        memmove(f->x + 3, f->x + 5, sizeof kept);
        f->x[16] = 336;
        handle_syscall(f);
        memcpy(f->x + 3, kept, sizeof kept);
        f->x[16] = 545;
        return true;
    default:
        return false;
    }
}

// Extended attributes, links and copies: what containermanagerd marks and moves the
// folders of apps with. Only in our own data; elsewhere reading is all there is.
static bool file_call(ik_frame *f, int64_t num) {
    uint64_t a = f->x[0], b = f->x[1], c = f->x[2], d = f->x[3];
    if (!P->managed) return false;
    if (num >= 234 && num <= 241) {
        bool by_fd = num & 1, lists = num >= 240, removes = num == 238 || num == 239, sets = num == 236 || num == 237;
        const char *path = by_fd ? fd_path(a) : guest_string(a), *real = NULL;
        ik_log("  path: %s\n", path ? path : "?");
        if (!path || (by_fd && !owns_fd(a))) { fail(f, EBADF); return true; }
        if (!by_fd && !(real = host_path(path))) { fail(f, ENOENT); return true; }
        if ((sets || removes) && !is_data(path)) { fail(f, EPERM); return true; }
        const int lent = by_fd ? LENT_NONE : lent_file(path);
        if (lent < 0 && lent != LENT_NONE) { fail(f, -lent); return true; }
        const int file = lent >= 0 ? lent : (int)a;
        if (lent >= 0) by_fd = true;
        static uint8_t value[1u << 16];
        char name[256] = "";
        if (!lists) { strlcpy(name, guest_string(b), sizeof name); ik_log("  attribute %s\n", name); }
        uint64_t at = lists ? b : c, room = lists ? c : removes ? 0 : d;
        size_t size = room < sizeof value ? (size_t)room : sizeof value;
        int options = (int)(lists ? d : removes ? c : f->x[5]);
        ssize_t n;
        if (lent >= 0) options &= ~XATTR_NOFOLLOW; // means nothing for an open file
        if (sets && (size != room || !copy_in(value, at, size))) { n = -1; errno = EINVAL; }
        else if (sets) n = by_fd ? fsetxattr(file, name, value, size, 0, options) : setxattr(real, name, value, size, 0, options);
        else if (removes) n = by_fd ? fremovexattr(file, name, options) : removexattr(real, name, options);
        else if (lists) n = by_fd ? flistxattr(file, at ? (char *)value : NULL, size, options)
                                  : listxattr(real, at ? (char *)value : NULL, size, options);
        else n = by_fd ? fgetxattr(file, name, at ? value : NULL, size, 0, options)
                       : getxattr(real, name, at ? value : NULL, size, 0, options);
        if (lent >= 0) { int error = errno; close(lent); errno = error; }
        if (n < 0) fail(f, errno);
        else if (!sets && !removes && at && n && !copy_out(at, value, (size_t)n)) fail(f, EFAULT);
        else done(f, (uint64_t)n);
        return true;
    }
    switch (num) {
    case 472: case 475: { // unlinkat(folder, path, flags), mkdirat(folder, path, mode)
        const char *path = path_at(a, b);
        ik_log("  path: %s\n", path);
        if (!is_data(path)) { fail(f, EPERM); return true; }
        int error = on_file(num == 475 ? IK_MKDIR : (c & 0x80 /* AT_REMOVEDIR */) ? IK_RMDIR : IK_UNLINK, path, NULL, (uint32_t)c, NULL);
        if (error) fail(f, -error); else done(f, 0);
        return true;
    }
    case 9: case 57: { // link(from, to), symlink(what it says, path)
        char first[512];
        strlcpy(first, guest_string(a), sizeof first);
        const char *to = guest_string(b);
        ik_log("  path: %s, for %s\n", to, first);
        if (!is_data(to) || (num == 9 && !is_data(first))) { fail(f, EPERM); return true; }
        int error = num == 57 ? on_file(IK_SYMLINK, to, first, 0, NULL) : on_file(IK_LINK, first, to, 0, NULL);
        if (error) fail(f, -error); else done(f, 0);
        return true;
    }
    case 58: case 473: { // readlink(path, buffer, size), readlinkat(folder, path, buffer, size)
        const char *path = num == 58 ? guest_string(a) : path_at(a, b);
        ik_file_answer found;
        uint64_t to = num == 58 ? b : c, room = num == 58 ? c : d;
        ik_log("  path: %s\n", path);
        int error = on_file(IK_READLINK, path, NULL, 0, &found);
        size_t n = error || found.length < 0 ? 0 : (size_t)found.length;
        if (n > room) n = (size_t)room;
        if (error) fail(f, -error);
        else if (n && !copy_out(to, found.text, n)) fail(f, EFAULT);
        else done(f, n);
        return true;
    }
    case 462: { // clonefileat(folder, from, folder, to, flags)
        char from[1024];
        strlcpy(from, path_at(a, b), sizeof from);
        const char *to = path_at(c, d);
        ik_log("  path: %s, copy of %s\n", to, from);
        if (!is_data(to)) { fail(f, EPERM); return true; }
        int error = on_file(IK_CLONE, from, to, (uint32_t)f->x[4], NULL);
        if (error) fail(f, -error); else done(f, 0);
        return true;
    }
    case 138: case 139: case 187: case 221: case 222: case 229: case 524: // utimes, futimes, fdatasync, setattrlist and relatives
    case 444: // change_fdguard_np: whoever closes a guarded file by mistake is not caught here
        ik_log("  acknowledged\n");
        done(f, 0);
        return true;
    default:
        return false;
    }
}

// Personas: the identities ("work", "system") a user can act as. iOS's kernel
// keeps the list and lets no app near it, so launchd and its services share one here.
enum { PERSONA_ALLOC = 1, PERSONA_DEALLOC = 3, PERSONA_GET = 4, PERSONA_INFO = 5,
       PERSONA_OF_PROCESS = 6, PERSONA_FIND = 7, PERSONA_FIND_BY_TYPE = 9 };

#define g_personas (S->personas)
static _Thread_local uint32_t t_persona; // the one it is about to start a program with
static _Thread_local uint32_t t_persona_type; // what launchd last looked for, just before starting a program

// Whose a persona is. The names iOS gives them end in the user's number, 0 for the system's.
static uint32_t persona_user(const persona_info *one) {
    if (strncmp(one->name, "FEEDEEEE-", 9) != 0 || strlen(one->name) != 36) return one->uid;
    const uint32_t user = (uint32_t)strtoul(one->name + 28, NULL, 16);
    return user ? user : UINT32_MAX;
}

// A program that launchd started before there were personas has the one of its user.
static const persona_info *persona_of(int pid) {
    const sh_member *p = sh_member_with(S, pid);
    const persona_info *own = NULL, *systems = NULL, *any = NULL;
    if (!p) return NULL; // nor has launchd one
    for (int i = 0; i < 16; i++) {
        const persona_info *one = &g_personas[i];
        if (one->id && one->id == p->persona) return one;
        if (!one->id || (uint32_t)one->type != (p->persona_type ? p->persona_type : 6)) continue;
        const uint32_t user = persona_user(one);
        if (!own && user == p->uid) own = one;
        if (!systems && user == UINT32_MAX) systems = one;
        if (!any) any = one;
    }
    return own ? own : systems ? systems : any;
}

// usermanagerd --init hands its personas to the kernel at every start of an iPhone.
// Once its list exists, Brew does that from the list, which saves a program's place.
static void gather_personas(CFTypeRef from, int depth) {
    if (!from || depth > 8) return;
    CFTypeID kind = CFGetTypeID(from);
    if (kind == CFDataGetTypeID()) {
        CFPropertyListRef inner = CFPropertyListCreateWithData(NULL, from, kCFPropertyListImmutable, NULL, NULL);
        if (inner) { gather_personas(inner, depth + 1); CFRelease(inner); }
    } else if (kind == CFArrayGetTypeID()) {
        for (CFIndex i = 0; i < CFArrayGetCount(from); i++) gather_personas(CFArrayGetValueAtIndex(from, i), depth + 1);
    } else if (kind == CFDictionaryGetTypeID()) {
        CFTypeRef id = CFDictionaryGetValue(from, CFSTR("UserPersonaID")), type = CFDictionaryGetValue(from, CFSTR("UserPersonaType"));
        CFTypeRef name = CFDictionaryGetValue(from, CFSTR("UserPersonaUniqueString"));
        if (id && type && name && CFGetTypeID(id) == CFNumberGetTypeID() && CFGetTypeID(type) == CFNumberGetTypeID() &&
            CFGetTypeID(name) == CFStringGetTypeID()) {
            persona_info one = { .version = 2, .uid = UINT32_MAX };
            int32_t number = 0, of = 0;
            CFNumberGetValue(id, kCFNumberSInt32Type, &number);
            CFNumberGetValue(type, kCFNumberSInt32Type, &of);
            // usermanagerd's kinds as its own table turns them into the kernel's
            one.type = of == 3 ? 4 : of == 5 ? 6 : of == 2 || of == 6 ? 2 : 0;
            one.id = (uint32_t)number;
            CFStringGetCString(name, one.name, sizeof one.name, kCFStringEncodingUTF8);
            one.uid = persona_user(&one);
            // For those iOS makes itself, the name says the kind as well (as seen when they are made).
            if (strncmp(one.name, "FEEDEEEE-", 9) == 0 && strlen(one.name) == 36)
                one.type = one.name[24] == '3' ? 4 : one.name[24] == '5' ? 6 : one.name[24] == '0' ? 5 : one.type;
            for (int i = 0; number > 0 && i < 16; i++) {
                if (g_personas[i].id == one.id) break;
                if (g_personas[i].id) continue;
                g_personas[i] = one;
                ik_log("  persona %u, kind %d: %s\n", one.id, one.type, one.name);
                break;
            }
            return;
        }
        CFIndex count = CFDictionaryGetCount(from);
        const void *values[64];
        if (count > 64) return;
        CFDictionaryGetKeysAndValues(from, NULL, values);
        for (CFIndex i = 0; i < count; i++) gather_personas(values[i], depth + 1);
    }
}

static void persona_call(ik_frame *f) { // (operation, flags, info, *id, *count, path)
    persona_info *known = g_personas;
    static uint32_t next = 1000;
    if (!P->managed) { fail(f, ENOSYS); return; }
    persona_info info = { 0 };
    uint64_t operation = f->x[0], info_at = f->x[2], id_at = f->x[3], count_at = f->x[4];
    uint32_t id = 0;
    if (info_at && copy_in(&info, info_at, 4)) {
        size_t size = info.version >= 2 ? sizeof info : sizeof info - 4;
        if (!copy_in(&info, info_at, size)) { fail(f, EFAULT); return; }
    }
    if (id_at) copy_in(&id, id_at, sizeof id);
    info.name[sizeof info.name - 1] = 0;
    ik_log("  persona operation %llu, id %u type %d %s\n", (unsigned long long)operation,
           operation == PERSONA_INFO || operation == PERSONA_DEALLOC ? id : info.id, info.type, info.name);
    persona_info *empty = NULL, *same = NULL;
    uint32_t wanted = operation == PERSONA_ALLOC ? info.id : id;
    for (int i = 0; i < 16; i++) {
        if (!known[i].id) { if (!empty) empty = &known[i]; }
        else if (known[i].id == wanted) same = &known[i];
    }
    switch (operation) {
    case PERSONA_ALLOC:
        if (same) { fail(f, EEXIST); return; }
        if (!empty) { fail(f, ENOMEM); return; }
        if (!info.id || info.id == UINT32_MAX) info.id = ++next; // 0 and -1 leave the choice to us
        else if (info.id > next && info.id < 100000) next = info.id;
        if ((id_at && !copy_out(id_at, &info.id, sizeof info.id)) || !copy_out(info_at + 4, &info.id, sizeof info.id)) {
            fail(f, EFAULT);
            return;
        }
        *empty = info;
        done(f, 0);
        return;
    case PERSONA_DEALLOC:
        if (!same) { fail(f, ESRCH); return; }
        memset(same, 0, sizeof *same);
        done(f, 0);
        return;
    case PERSONA_INFO: {
        if (!same) { fail(f, ESRCH); return; }
        persona_info answer = *same;
        answer.version = info.version;
        if (!copy_out(info_at, &answer, info.version >= 2 ? sizeof answer : sizeof answer - 4)) fail(f, EFAULT);
        else done(f, 0);
        return;
    }
    case PERSONA_GET: case PERSONA_OF_PROCESS: { // the caller's own; or the one of the process in *id
        const persona_info *one = persona_of(operation == PERSONA_GET || !id ? P->pid : (int)id);
        if (!one) { fail(f, ESRCH); return; }
        persona_info answer = *one;
        answer.version = info.version;
        bool given = operation == PERSONA_GET ? copy_out(id_at, &answer.id, sizeof answer.id)
                                              : copy_out(info_at, &answer, info.version >= 2 ? sizeof answer : sizeof answer - 4);
        ik_log("  it is %u\n", one->id);
        if (given) done(f, 0); else fail(f, EFAULT);
        return;
    }
    case PERSONA_FIND: case PERSONA_FIND_BY_TYPE: {
        uint64_t room = 0, found = 0;
        if (P->first_process && operation == PERSONA_FIND_BY_TYPE) t_persona_type = (uint32_t)info.type;
        if (!count_at || !copy_in(&room, count_at, sizeof room)) { fail(f, EFAULT); return; }
        for (int i = 0; i < 16; i++) {
            if (!known[i].id || (operation == PERSONA_FIND ? strcmp(known[i].name, info.name) != 0 : known[i].type != info.type))
                continue;
            if (found < room && id_at) copy_out(id_at + found * 4, &known[i].id, 4);
            found++;
        }
        copy_out(count_at, &found, sizeof found);
        if (found) done(f, 0); else fail(f, ESRCH);
        return;
    }
    default:
        fail(f, ESRCH);
    }
}

static void handle_syscall(ik_frame *f) {
    if (routine(f)) return;
    // A program that draws runs until it is stopped, and is no longer logged.
    // Services run for as long as they are given, so only their log ends there.
    if (P->managed) {
        const bool hushed = ik_hush(false);
        if (!hushed && ++g_calls == log_limit()) ik_log("%d calls logged; from here on only what matters most\n", g_calls);
        ik_hush(hushed);
    } else if (!ik_log_muted() && ++g_calls > MAX_CALLS) {
        ik_log("stopping: %d calls made\n", MAX_CALLS);
        ik_exit_guest(-2);
    }
    // The platform trap is a 32-bit value; everything else is a signed number.
    if ((uint32_t)f->x[16] == PLATFORM) {
        ik_log("platform call %llu (0x%llx)\n", (unsigned long long)f->x[3], (unsigned long long)f->x[0]);
        if (f->x[3] == 2) ik_set_guest_tsd(f->x[0]); // set thread pointer
        f->x[0] = 0;
        return;
    }
    int64_t num = (int32_t)f->x[16];
    if (num == 0) { // indirect syscall: number in x0, arguments shifted
        num = (int32_t)f->x[0];
        memmove(&f->x[0], &f->x[1], 8 * sizeof f->x[0]);
    }
    uint64_t a = f->x[0], b = f->x[1], c = f->x[2];
    if (P->managed && !P->first_process) ik_log("[%d] ", P->number); // which program is asking
    ik_log("%lld %s(0x%llx, 0x%llx, 0x%llx)\n", (long long)num, name_of(num),
           (unsigned long long)a, (unsigned long long)b, (unsigned long long)c);

    if (num < 0) { // Mach traps return a kern_return_t or a port, no carry
        switch (num) {
        case -10: { // mach_vm_allocate(target, *addr, size, flags)
            vm_address_t at = 0;
            kern_return_t kr = vm_allocate(mach_task_self(), &at, (vm_size_t)c, VM_FLAGS_ANYWHERE);
            uint64_t out = at;
            if (kr == KERN_SUCCESS && !copy_out(b, &out, sizeof out)) kr = KERN_INVALID_ADDRESS;
            if (kr == KERN_SUCCESS) note_owned(at, (vm_size_t)c);
            else ik_log("  -> %d\n", kr);
            f->x[0] = (uint64_t)kr;
            return;
        }
        case -12: f->x[0] = guest_releases(b, c) ? KERN_SUCCESS : KERN_INVALID_ADDRESS; return;
        case -48: case -49: case -51: case -52: case -53: // swap files: the host has its own
            if (!P->first_process) { f->x[0] = KERN_FAILURE; return; }
            ik_log("  acknowledged\n");
            f->x[0] = KERN_SUCCESS;
            return;
        case -15: { // mach_vm_map(target, *addr, size, mask, flags, protection)
            uint64_t wanted = 0;
            if (!copy_in(&wanted, b, sizeof wanted)) { f->x[0] = KERN_INVALID_ADDRESS; return; }
            vm_address_t at = (vm_address_t)wanted;
            int flags = (int)f->x[4] & (VM_FLAGS_ANYWHERE | 0xFF000000);
            if (((int)f->x[4] & VM_FLAGS_OVERWRITE) && guest_owns(at, (vm_size_t)c)) flags |= VM_FLAGS_OVERWRITE;
            ik_log("  want 0x%llx flags 0x%x prot %d\n", (unsigned long long)wanted, (int)f->x[4], (int)f->x[5]);
            kern_return_t kr = vm_map(mach_task_self(), &at, (vm_size_t)c, (vm_address_t)f->x[3],
                                      flags, MEMORY_OBJECT_NULL, 0, FALSE,
                                      VM_PROT_READ | VM_PROT_WRITE, VM_PROT_READ | VM_PROT_WRITE,
                                      VM_INHERIT_DEFAULT);
            uint64_t out = at;
            if (kr == KERN_SUCCESS && !copy_out(b, &out, sizeof out)) kr = KERN_INVALID_ADDRESS;
            if (kr == KERN_SUCCESS) note_owned(at, (vm_size_t)c);
            else ik_log("  -> %d\n", kr);
            f->x[0] = (uint64_t)kr;
            return;
        }
        case -44: { // task_name_for_pid(task, pid, *name): a right that stands for a program
            // runningboardd wants one of everybody it deals with. The guests are parts of
            // Brew's processes, so it is the right that stands for the one they are in.
            const sh_member *m = P->managed ? sh_member_with(S, (int)b) : NULL;
            mach_port_t name = MACH_PORT_NULL;
            kern_return_t kr = KERN_FAILURE;
            if (m && !m->finished) {
                kr = task_name_for_pid(mach_task_self(), m->real ? m->real : getpid(), &name);
                if (kr != KERN_SUCCESS) kr = task_get_special_port(mach_task_self(), TASK_NAME_PORT, &name);
            }
            if (kr == KERN_SUCCESS && !copy_out(c, &name, sizeof name)) kr = KERN_INVALID_ADDRESS;
            t_named.name = kr == KERN_SUCCESS ? name : MACH_PORT_NULL;
            t_named.pid = (int)b;
            ik_log("  a name for %d: 0x%x (%d)\n", (int)b, name, kr);
            f->x[0] = (uint64_t)kr;
            return;
        }
        default:
            if (!passes_to_kernel(num)) {
                ik_log("  unimplemented trap\n");
                f->x[0] = KERN_FAILURE;
                return;
            }
            // The kernel cannot fault a lazy cache page in; do it first.
            for (int i = 0; i < 8; i++) cache_ensure(f->x[i], i ? 256 : 4096);
            // For mach_msg2 the send size is the upper half of the third argument.
            if (num == -47 && kept_reply(f)) return;
            uint32_t request_id = num == -47 && (f->x[1] & 1) ? (uint32_t)(f->x[4] >> 32) : 0;
            if (request_id >= 2800 && request_id < 2900 && iokit_answers(f, request_id)) return;
            uint64_t refusal;
            if (num == -100 && ik_iokit_trap((uint32_t)a, &refusal)) { f->x[0] = refusal; return; }
            if ((request_id == XPC_CHECK_IN || request_id == XPC_LOOK_UP || request_id == XPC_EVENT_LIST ||
                 request_id == XPC_EVENT_POLL) && !P->managed && launchd_answers(f, request_id))
                return;
            if (request_id == XPC_LOOK_UP && P->managed && !P->first_process) {
                ik_frame plain = *f; // the call as it would be without a message vector
                struct { uint64_t from, into; uint32_t size, room; } vector;
                if ((f->x[1] & 0x100000000ull) && copy_in(&vector, f->x[0], sizeof vector)) {
                    plain.x[0] = vector.from;
                    plain.x[2] = (f->x[2] & 0xFFFFFFFFull) | (uint64_t)vector.size << 32;
                    plain.x[6] = (f->x[6] & ~0xFFFFFFFFull) | vector.room;
                } else vector.into = 0;
                if (refused_before(f)) return;
                if (lent_service(&plain, vector.into)) { f->x[0] = plain.x[0]; return; }
            }
            // With MACH64_MSG_VECTOR the first argument is not the message itself.
            if (num == -47 && (f->x[1] & 0x100000000ull)) ik_log("  message id %u, in parts\n", request_id);
            else if ((num == -47 || num == -31) && (f->x[1] & 1 /* send */) && answered_locally(f->x[0])) { f->x[0] = 0; return; }
            ik_log("  calling\n"); // the last line seen if the kernel kills us
            uint64_t message = f->x[0];
            uint64_t port_args[4] = { f->x[0], f->x[1], f->x[2], f->x[3] };
            uint32_t which = 0; // of task_get_special_port, after its header and NDR record
            struct { uint64_t from; uint32_t size; bool wanted; } noted = { 0 };
            uint64_t receives_at = 0, renamed = 0;
            char wanted_name[64] = ""; // the service this asks launchd for
            char last = 0; // the letter that was changed
            uint64_t lent = 0, guest_pid = 0, own_port = f->x[3];
            bool aside = false; // sent to iOS's launchd as it is
            uint64_t answer_at = 0;
            bool counts = true; // this check-in, for those who wait for one
            if (num == -47 && P->managed) {
                bool kernel = f->x[1] & 0x200000000ull; // to iOS's kernel, not to a program
                // MACH64_MSG_VECTOR: the message is described by an entry of
                // its own, {send from, receive into, send size, receive room}.
                struct { uint64_t from, into; uint32_t size, room; } vector = { message, 0, (uint32_t)(f->x[2] >> 32), 0 };
                bool vectored = (f->x[1] & 0x100000000ull) && copy_in(&vector, message, sizeof vector);
                if ((f->x[1] & 1) && !P->first_process && request_id == XPC_HELLO && given_name((uint32_t)f->x[3])) {
                    uint32_t ports[SH_PORTS];
                    const uint32_t count = carried_ports(vector.from, vector.size, ports);
                    for (uint32_t i = 0; i < count; i++)
                        if (ports[i]) note_given(ports[i], (uint32_t)f->x[3], given_name((uint32_t)f->x[3]));
                }
                if ((f->x[1] & 1) && !P->first_process && (request_id == XPC_CHECK_IN || request_id == XPC_OFFER)) {
                    uint8_t request[512];
                    char offers[64];
                    if (vector.size <= sizeof request && copy_in(request, vector.from, vector.size) &&
                        service_name(request, vector.size, offers, sizeof offers)) add_name(&g_offering, offers);
                }
                if ((f->x[1] & 1) && !P->first_process && (request_id == XPC_FIND || request_id == XPC_LOOK_UP)) {
                    uint8_t request[512];
                    if (vector.size > sizeof request || !copy_in(request, vector.from, vector.size) ||
                        !service_name(request, vector.size, wanted_name, sizeof wanted_name)) wanted_name[0] = 0;
                }
                if ((f->x[1] & 1) && !P->first_process && request_id == XPC_FIND &&
                    (lent = lend_compiler(vector.from, vector.size, &guest_pid))) {
                    f->x[3] = (own_port & ~0xFFFFFFFFull) | bootstrap_port;
                    kernel = true; // to nobody we keep notes about
                } else if ((f->x[1] & 1) && !P->first_process && request_id == XPC_FIND && wants_log_viewer(vector.from, vector.size)) {
                    f->x[3] = (own_port & ~0xFFFFFFFFull) | bootstrap_port;
                    kernel = aside = true;
                } else if ((f->x[1] & 1) && !P->first_process && (request_id == XPC_FIND || request_id == XPC_LOOK_UP) &&
                    (renamed = unserved_name(vector.from, vector.size)) && copy_in(&last, renamed, 1)) copy_out(renamed, "?", 1);
                if ((f->x[1] & 1) && !kernel && !P->first_process) log_request(vector.from, vector.size, (uint32_t)f->x[3], request_id);
                noted.wanted = (f->x[1] & 1) && !kernel;
                noted.from = vector.from;
                noted.size = vector.size;
                if ((f->x[1] & 1) && request_id == 3409) copy_in(&which, message + 32, sizeof which);
                if (f->x[1] & 2) answer_at = !vectored ? message : vector.into ? vector.into : vector.from;
                if (!kernel || lent) receives_at = answer_at;
                if (request_id == XPC_CHECK_IN && S->wanted[0]) {
                    uint8_t request[512];
                    char name[64];
                    counts = vector.size <= sizeof request && copy_in(request, vector.from, vector.size) &&
                             service_name(request, vector.size, name, sizeof name) && strcmp(name, S->wanted) == 0;
                }
                if (request_id >= XPC_CHECK_IN && request_id <= XPC_LOOK_UP && !P->first_process)
                    ik_log("  process %d (%d) asks launchd: %s\n", P->number, P->pid,
                           request_id == XPC_CHECK_IN ? "check in" : "look up");
            }
            if (request_id == 4811) { // the allocator's reservation: address and size
                uint64_t span[2] = { 0 };
                copy_in(span, message + 48, sizeof span);
                ik_log("  reserves 0x%llx at 0x%llx\n", (unsigned long long)span[1], (unsigned long long)span[0]);
            }
            // As late as possible: a thread that comes in between sends first, though it is noted second.
            const int note = !noted.wanted ? -1 : note_send((uint32_t)f->x[2], (uint32_t)f->x[3], (uint32_t)(f->x[3] >> 32),
                                                            (uint32_t)(f->x[4] >> 32), noted.size, noted.from);
            f->x[0] = ik_raw_trap(f->x, num);
            if (aside) {
                uint64_t there = 0, at;
                f->x[3] = own_port;
                // libxpc ends the program if the answer names another one than itself.
                if (!f->x[0] && (at = number_at(answer_at, 512, "req_pid")) && copy_in(&there, at, sizeof there) && there == (uint64_t)getpid()) {
                    there = (uint64_t)P->pid;
                    copy_out(at, &there, sizeof there);
                }
            }
            if (lent) {
                uint64_t there = 0, brew = (uint64_t)getpid(), at;
                f->x[3] = own_port;
                if (copy_in(&there, lent, sizeof there) && there == brew) copy_out(lent, &guest_pid, sizeof guest_pid);
                if (!f->x[0] && (at = number_at(receives_at, 512, "req_pid")) && copy_in(&there, at, sizeof there) && there == brew)
                    copy_out(at, &guest_pid, sizeof guest_pid); // the answer says whom it is for
                ik_log("  the shader compiler: 0x%llx\n", (unsigned long long)f->x[0]);
            }
            char now = 0;
            if (renamed && copy_in(&now, renamed, 1) && now == '?') copy_out(renamed, &last, 1); // unless the answer is there
            if (note >= 0 && f->x[0] >= 0x10000001 && f->x[0] < 0x10004000) forget_send(note); // not sent
            if (receives_at && !f->x[0]) correct_received(receives_at);
            if (wanted_name[0] && receives_at && !f->x[0]) {
                struct { mach_msg_header_t head; mach_msg_body_t body; mach_msg_port_descriptor_t port; } answer;
                if (copy_in(&answer, receives_at, sizeof answer) && (answer.head.msgh_bits & MACH_MSGH_BITS_COMPLEX) &&
                    answer.body.msgh_descriptor_count && answer.port.type == MACH_MSG_PORT_DESCRIPTOR) note_given(answer.port.name, answer.port.name, wanted_name);
            }
            if (renamed && t_bright && !f->x[0]) keep_refusal(receives_at);
            if (request_id == 2862 && !f->x[0] && !(f->x[1] & 0x100000000ull)) iokit_opened(f, own_port, message);
            if (request_id == XPC_CHECK_IN && P->managed && !P->first_process && !f->x[0]) {
                mach_msg_header_t answer; // with a port in it, unless it was refused
                bool accepted = copy_in(&answer, message, sizeof answer) && (answer.msgh_bits & MACH_MSGH_BITS_COMPLEX);
                if (accepted && counts) g_checked_in = true;
                ik_log("  check in: %s\n", accepted ? "accepted" : "refused");
            }
            if (which == TASK_BOOTSTRAP_PORT && P->bootstrap && !f->x[0]) {
                struct { mach_msg_header_t head; mach_msg_body_t body; mach_msg_port_descriptor_t port; } answer;
                if (copy_in(&answer, message, sizeof answer) && answer.head.msgh_id == 3509 &&
                    (answer.head.msgh_bits & MACH_MSGH_BITS_COMPLEX)) {
                    if (answer.port.name) mach_port_deallocate(mach_task_self(), answer.port.name);
                    mach_port_mod_refs(mach_task_self(), P->bootstrap, MACH_PORT_RIGHT_SEND, 1);
                    answer.port.name = P->bootstrap;
                    copy_out(message, &answer, sizeof answer);
                    ik_log("  bootstrap port: launchd's, 0x%x\n", P->bootstrap);
                }
            }
            if (num == -24 && f->x[0] && P->first_process) {
                // mach_port_construct(task, options, context, *name). Only the
                // real launchd may make "service" ports; an ordinary one does.
                uint8_t options[24], plain[24]; // flags, queue limit, details of the service
                uint32_t flags;
                if (copy_in(options, port_args[1], sizeof options)) {
                    memcpy(&flags, options, sizeof flags);
                    memcpy(plain, options, sizeof plain);
                    uint32_t kept = flags & 0xBF; // guard, limits, rights: not filtering, service or reply kinds
                    memcpy(plain, &kept, sizeof kept);
                    memset(plain + 8, 0, sizeof plain - 8);
                    copy_out(port_args[1], plain, sizeof plain);
                    uint64_t args[8] = { port_args[0], port_args[1], port_args[2], port_args[3] };
                    ik_log("  refused (0x%llx) with flags 0x%x, trying 0x%x\n", (unsigned long long)f->x[0], flags, kept);
                    f->x[0] = ik_raw_trap(args, num);
                    copy_out(port_args[1], options, sizeof options);
                    // Only launchd's domains have ports with these flags. The
                    // system's comes first and is known by its slot, the user's next.
                    uint32_t name = 0;
                    if (!f->x[0] && flags == DOMAIN_PORT && g_launchd_port && !g_user_port &&
                        copy_in(&name, port_args[3], sizeof name) && name != g_launchd_port) {
                        g_user_port = name;
                        ik_log("  kept: launchd takes requests for the user on 0x%x\n", name);
                    }
                }
            }
            if (P->managed && (num == -47 || num == -31)) {
                // task_info's audit token must agree with the pid and user we give.
                struct { mach_msg_header_t head; uint32_t ndr[2], result, count, token[8]; } info;
                // And with those of another program, if this is the name it was just given for one:
                // all guests in a process share its name, and iOS may only have let it have its own.
                const sh_member *whose = t_named.name && (uint32_t)own_port == t_named.name ? sh_member_with(S, t_named.pid) : NULL;
                if (copy_in(&info, message, sizeof info) && info.head.msgh_id == 3505 && info.count == 8 &&
                    info.head.msgh_size == sizeof info && !info.result &&
                    (whose ? sh_is_family(S, (int)info.token[5]) : info.token[5] == (uint32_t)getpid())) {
                    if (whose) sh_token(S, whose->real, info.token); // the rest as on the messages it sends
                    info.token[1] = info.token[2] = info.token[3] = info.token[4] = whose ? whose->uid : P->uid; // user and group ids
                    info.token[5] = (uint32_t)(whose ? whose->pid : P->pid);
                    copy_out(message, &info, sizeof info);
                    if (whose) ik_log("  the token of %d\n", whose->pid);
                }
            }
            if (num == -47 || num == -31) {
                // A MIG reply carries its own result after the header.
                struct { mach_msg_header_t head; uint32_t words[4]; } reply;
                if (copy_in(&reply, receives_at ? receives_at : message, sizeof reply))
                    ik_log("  reply id %d size %u bits 0x%x words 0x%x 0x%x 0x%x\n", reply.head.msgh_id,
                           reply.head.msgh_size, reply.head.msgh_bits, reply.words[0], reply.words[1],
                           reply.words[2]);
            }
            ik_log("  -> 0x%llx\n", (unsigned long long)f->x[0]);
            return;
        }
    }

    if (more_calls(f, num) || file_call(f, num)) return;
    switch (num) {
    case 1:
        P->exit_called = true;
        ik_exit_guest((int)a);
    case 4: case 397: guest_write_all(f, a, b, c); return;
    case 121: case 412: { // writev(fd, parts, count)
        if (owns_fd(a) && is_data(fd_path(a)) && c && c <= 1024) {
            int64_t moved = 0;
            for (uint64_t i = 0; i < c; i++) {
                struct { uint64_t from, size; } part;
                if (!copy_in(&part, b + i * sizeof part, sizeof part)) { fail(f, EFAULT); return; }
                const int64_t n = write_file(a, part.from, part.size, -1);
                if (n < 0 && !moved) { fail(f, (int)-n); return; }
                if (n > 0) moved += n;
                if (n < 0 || (uint64_t)n < part.size) break;
            }
            done(f, (uint64_t)moved);
            return;
        }
        // A message; what does not fit counts as not written yet.
        struct { uint64_t from, size; } parts[16];
        static uint8_t whole[1u << 16];
        size_t count = c < 16 ? (size_t)c : 16, len = 0;
        if (!count || !copy_in(parts, b, count * sizeof parts[0])) { fail(f, count ? EFAULT : EINVAL); return; }
        for (size_t i = 0; i < count && len < sizeof whole; i++) {
            size_t part = parts[i].size < sizeof whole - len ? (size_t)parts[i].size : sizeof whole - len;
            if (part && !copy_in(whole + len, parts[i].from, part)) { fail(f, EFAULT); return; }
            len += part;
        }
        guest_write(f, a, whole, len);
        return;
    }
    case 520: case 521: // (namespace, code, payload, size, reason string)
        ik_log("  guest aborted: %s\n", guest_string(f->x[4]));
        ik_exit_guest(-3);
    case 5: case 398: guest_open(f, guest_string(a), (int)b, (int)c); return;
    case 463: case 464: { // openat: join a relative path onto the directory we opened
        guest_open(f, path_at(a, b), (int)c, (int)f->x[3]);
        return;
    }
    case 6: case 399: case 442:
        // Small programs keep theirs until the run ends, so numbers are not
        // reused. launchd opens far too many for that.
        if (P->managed && owns_fd(a)) {
            for (int i = 0; i < g_fd_count; i++) {
                if ((uint64_t)g_fds[i] != a) continue;
                if (!P->fd_inherited[i]) close(g_fds[i]);
                g_fd_count--;
                g_fds[i] = g_fds[g_fd_count];
                P->fd_inherited[i] = P->fd_inherited[g_fd_count];
                memcpy(g_fd_paths[i], g_fd_paths[g_fd_count], sizeof g_fd_paths[0]);
                break;
            }
            done(f, 0);
            return;
        }
        if (!owns_fd(a) && a > 2) fail(f, EBADF); else done(f, 0);
        return;
    case 3: case 396: guest_read(f, a, b, c, -1); return;
    case 153: guest_read(f, a, b, c, (int64_t)f->x[3]); return;
    case 33: case 338: case 340: {
        const char *path = guest_string(a);
        ik_log("  path: %s\n", path);
        ik_file_answer found;
        if (num == 33 && !P->sees_system) { if (host_path(path)) done(f, 0); else fail(f, ENOENT); return; }
        int error = num == 33 ? on_file(IK_ACCESS, path, NULL, (uint32_t)b & (R_OK | W_OK), &found)
                              : on_file(IK_STAT, path, NULL, 0, &found);
        if (error) fail(f, -error);
        else if (num == 33) done(f, 0);
        else guest_stat(f, 0, &found.st, b);
        return;
    }
    case 339: {
        struct stat st;
        if (!owns_fd(a)) fail(f, EBADF);
        else guest_stat(f, fstat((int)a, &st), &st, b);
        return;
    }
    case 41: // dup
    case 92: case 406: { // fcntl: F_GETPATH, F_GETFL and the duplicating ones need a real answer
        bool twin = num == 41 || b == 0 || b == 67; // F_DUPFD, F_DUPFD_CLOEXEC
        if (!owns_fd(a)) { fail(f, EBADF); return; }
        if (twin) {
            int fd = g_fd_count < MAX_FDS ? dup((int)a) : -1;
            if (fd < 0) { fail(f, EMFILE); return; }
            char path[256];
            strlcpy(path, fd_path(a), sizeof path);
            strlcpy(g_fd_paths[g_fd_count], path, sizeof g_fd_paths[0]);
            P->fd_inherited[g_fd_count] = false;
            g_fds[g_fd_count++] = fd;
            done(f, (uint64_t)fd);
        } else if (b == 3) {
            int flags = fcntl((int)a, F_GETFL);
            if (flags < 0) fail(f, errno); else done(f, (uint64_t)flags);
        } else if ((b == 97 || b == 98) && strcmp(fd_path(a), TRAMPOLINES) == 0) {
            int result = fcntl((int)a, (int)b, (void *)c); // F_ADDFILESIGS_RETURN, F_CHECK_LV: the signature
            ik_log("  signature step %d: %s\n", (int)b, result < 0 ? strerror(errno) : "ok");
            if (result < 0) fail(f, errno); else done(f, (uint64_t)result);
        } else if (b == 50 && !copy_out(c, fd_path(a), strlen(fd_path(a)) + 1)) fail(f, EFAULT);
        else done(f, 0);
        return;
    }
    case 328: // __pthread_kill(thread, signal): abort() and failed checks
        ik_log("  ends itself with signal %d\n", (int)b);
        if (b != SIGABRT) { fail(f, ENOTSUP); return; }
        ik_exit_guest(-4);
    case 46: case 48: case 329: { // sigaction, sigprocmask, pthread_sigmask: no signals are delivered yet
        const uint8_t none[16] = { 0 };
        if (c && !copy_out(c, none, num == 46 ? 16 : 4)) fail(f, EFAULT); else done(f, 0);
        return;
    }
    case 95: done(f, 0); return; // fsync: the guest only writes to sinks
    case 73: if (guest_releases(a, b)) done(f, 0); else fail(f, EINVAL); return; // munmap
    case 74: guest_protect(a, b, (int)c); done(f, 0); return;
    case 197: { // mmap(addr, len, prot, flags, fd, offset): data only, as a copy
        uint64_t fd = f->x[4], offset = f->x[5];
        if ((f->x[3] & MAP_FIXED) && !(f->x[3] & MAP_ANON) && owns_fd(fd) && strcmp(fd_path(fd), TRAMPOLINES) == 0 &&
            guest_owns(a, (vm_size_t)b)) {
            void *at = mmap((void *)a, (size_t)b, (int)c, MAP_FIXED | MAP_PRIVATE, (int)fd, (off_t)offset);
            ik_log("  a part of the library, protection %d: %s\n", (int)c, at == MAP_FAILED ? strerror(errno) : "ok");
            if (at == MAP_FAILED) fail(f, errno); else done(f, a);
            return;
        }
        if ((f->x[3] & MAP_FIXED) || (c & PROT_EXEC)) { ik_log("  unsupported mmap\n"); fail(f, ENOTSUP); return; }
        // What is shared must be the file itself: others see the changes, and msync writes them back.
        if (!(f->x[3] & MAP_ANON) && owns_fd(fd) && ((f->x[3] & MAP_SHARED) || strncmp(fd_path(fd), "/data/.shm-", 11) == 0) &&
            is_data(fd_path(fd))) {
            void *shared = mmap(NULL, (size_t)b, (int)c & (PROT_READ | PROT_WRITE), MAP_SHARED, (int)fd,
                                (off_t)offset);
            if (shared == MAP_FAILED) fail(f, errno); else done(f, (uint64_t)shared);
            return;
        }
        void *at = mmap(NULL, (size_t)b, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (at == MAP_FAILED) { fail(f, errno); return; }
        if (!(f->x[3] & MAP_ANON)) {
            if (!owns_fd(fd)) { munmap(at, (size_t)b); fail(f, EBADF); return; }
            if (pread((int)fd, at, (size_t)b, (off_t)offset) < 0) { munmap(at, (size_t)b); fail(f, errno); return; }
        }
        done(f, (uint64_t)at);
        return;
    }
    case 427: { // fsgetpath(buf, buflen, fsid, objid): only the cache file
        const char *path = cache_path();
        size_t len = strlen(path) + 1;
        if (b < len) fail(f, ENOSPC);
        else if (!copy_out(a, path, len)) fail(f, EFAULT);
        else done(f, len);
        return;
    }
    case 336: { // proc_info(callnum, pid, flavor, arg, buffer, size): ourselves only
        // libdispatch's logging buffer setup crashes without PROC_PIDUNIQIDENTIFIERINFO.
        static uint8_t info[4096];
        uint64_t size = f->x[5];
        if (P->managed && is_stand_in(b) && a == 2 && c == 25) { // why it ended: nothing special
            static const uint8_t none[24];
            if (size < sizeof none || !copy_out(f->x[4], none, sizeof none)) fail(f, EFAULT);
            else done(f, sizeof none);
            return;
        }
        uint64_t asked = b;
        if (P->managed && a == 2 && c == 11 && (b == 1 || is_stand_in(b))) { // where its program is
            const sh_member *other = sh_member_with(S, (int)b);
            const char *where = b == 1 ? "/sbin/launchd" : other ? other->path : "/usr/libexec/xpcproxy";
            size_t length = strlen(where);
            if (size <= length || !copy_out(f->x[4], where, length + 1)) fail(f, EFAULT); else done(f, length);
            return;
        }
        if (P->managed && (b == 1 || is_stand_in(b))) b = (uint64_t)getpid();
        if (P->managed && a != 2 && a != 0xF) { // limits and usage of a process
            ik_log("  acknowledged\n");
            done(f, 0);
            return;
        }
        if (a != 2 /* PIDINFO */ || b != (uint64_t)getpid() || size > sizeof info) {
            ik_log("  unimplemented\n");
            fail(f, ENOSYS);
            return;
        }
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        int n = (int)syscall(336, (int)a, (int)b, (int)c, f->x[3], size ? info : NULL, (int)size);
#pragma clang diagnostic pop
        if (n > 0 && P->managed && asked != b) { // everyone is the same process underneath
            uint32_t *word = (uint32_t *)info;
            size_t unique = c == 17 ? 16 : c == 18 ? 136 + 16 : 0; // after the uuid
            if (c == 13) { word[0] = (uint32_t)asked; word[1] = asked != 1; word[2] = (uint32_t)asked; }
            if (c == 3 || c == 18) { word[3] = (uint32_t)asked; word[4] = asked != 1; word[5] = word[6] = uid_of(asked); }
            if (asked != 1 && (c == 3 || c == 13 || c == 18)) // user and group: effective, real, saved
                for (int i = 0; i < 6; i++) word[(c == 13 ? 9 : 5) + i] = uid_of(asked);
            if (unique && unique + 8 <= (size_t)n) *(uint64_t *)(info + unique) += asked;
        }
        if (n < 0) fail(f, errno);
        else if (n && size && !copy_out(f->x[4], info, (size_t)n < size ? (size_t)n : (size_t)size)) fail(f, EFAULT);
        else done(f, (uint64_t)n);
        ik_log("  -> %d\n", n);
        return;
    }
    case 381: { // mac_syscall(policy, call, arg): sandbox questions about ourselves
        // 2 is sandbox_check, 0x43 is sandbox_get_container_expected (without
        // which containermanager aborts). Both only read; nothing else passes.
        const char *policy = guest_string(a);
        ik_log("  policy %s\n", policy);
        // Other Sandbox calls ask to confine the process further. The guest is
        // already inside our own app's sandbox, and applying a profile would
        // confine the app itself, so they are acknowledged and not performed.
        if (strcmp(policy, "Sandbox") == 0 && b != 2 && b != 0x43) {
            ik_log("  sandbox call 0x%llx acknowledged, not applied\n", (unsigned long long)b);
            done(f, 0);
            return;
        }
        if (strcmp(policy, "Sandbox") == 0 && b == 2 && P->managed) { // may this program do that: yes
            done(f, 0);
            return;
        }
        if (strcmp(policy, "AMFI") == 0 && b == 102 && P->managed) {
            // amfi_launch_constraint_matches_process(whom, rules, size, result): whether a
            // program is one that Apple's rules allow here. All of them are. The result
            // starts with the verdict, 0 for a match. (Found by iDroid, kernel/bsd.cpp.)
            uint64_t result_at = 0;
            const uint32_t match = 0;
            if (!copy_in(&result_at, c + 0x30, sizeof result_at) || !copy_out(result_at, &match, sizeof match)) fail(f, EFAULT);
            else done(f, 0);
            return;
        }
        if (strcmp(policy, "Sandbox") != 0) {
            ik_log("  unimplemented\n");
            fail(f, ENOSYS);
            return;
        }
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        int result = (int)syscall(381, "Sandbox", (int)b, (void *)c);
#pragma clang diagnostic pop
        ik_log("  -> %d\n", result);
        if (result < 0) fail(f, errno); else done(f, (uint64_t)result);
        return;
    }
    case 170: // csops_audittoken, with one more argument
        if (!P->managed) break;
        // fall through
    case 169: { // csops(pid, operation, buffer, size): reading about ourselves
        static uint8_t blob[16384];
        uint64_t size = f->x[3];
        if (P->managed && !P->first_process && a == 0) a = (uint64_t)P->pid; // 0 is the caller
        if (P->managed && is_stand_in(a) && b == 0) {
            const uint32_t flags = 0x26000301; // valid, hard, kill, signed, platform binary
            if (!copy_out(c, &flags, sizeof flags)) fail(f, EFAULT); else done(f, 0);
            return;
        }
        // What Apple signed the program with: identity, permissions as text and binary.
        const sh_member *signer = P->managed && a != 1 && is_stand_in(a) ? sh_member_with(S, (int)a) : NULL;
        if (signer && signature_part(signer, 0) && (b == 7 || b == 11 || b == 14 || b == 16)) {
            static uint8_t named[8 + 256];
            const uint8_t *answer = NULL;
            uint32_t length = 0;
            if (b == 7 || b == 16) { // a program without any gets an empty answer
                if ((answer = signature_part(signer, b == 7 ? 5 : 7))) length = big_endian(answer + 4);
            } else if ((answer = signed_name(signer, b == 14, named, sizeof named))) length = big_endian(answer + 4);
            else { ik_log("  no such name\n"); fail(f, ENOENT); return; }
            uint8_t head[8] = { 0 };
            if (answer) memcpy(head + 4, answer + 4, 4);
            ik_log("  signature of %s: %u bytes for question %llu\n", signer->path, length, (unsigned long long)b);
            if (size < sizeof head) fail(f, ERANGE);
            else if (!answer) { if (copy_out(c, head, sizeof head)) done(f, 0); else fail(f, EFAULT); }
            else if (size < length) { copy_out(c, head, sizeof head); fail(f, ERANGE); }
            else if (!copy_out(c, answer, length)) fail(f, EFAULT);
            else done(f, 0);
            return;
        }
        if (P->managed && is_stand_in(a) && b == 11) { // its identity: type, length, text
            const char *name = g_stand_in_names[a - STAND_IN_FIRST];
            uint8_t answer[8 + 64] = { 0 };
            size_t length = 8 + strlen(name) + 1;
            uint32_t swapped = __builtin_bswap32((uint32_t)length);
            memcpy(answer + 4, &swapped, sizeof swapped);
            strlcpy((char *)answer + 8, name, 64);
            if (!copy_out(c, answer, size < length ? 8 : length)) fail(f, EFAULT);
            else if (size < length) fail(f, ERANGE);
            else done(f, 0);
            return;
        }
        if (P->managed && (a == 1 || is_stand_in(a))) a = (uint64_t)getpid();
        bool reads = b == 0 || b == 5 || b == 7 || b == 11 || b == 14 || b == 16;
        if (P->managed && !reads) {
            ik_log("  acknowledged\n");
            done(f, 0);
            return;
        }
        if (a != (uint64_t)getpid() || !reads || size > sizeof blob || !copy_in(blob, c, (size_t)size)) {
            ik_log("  unimplemented\n");
            fail(f, ENOSYS);
            return;
        }
        int result = csops((pid_t)a, (unsigned)b, blob, (size_t)size);
        int error = errno;
        if (size && !copy_out(c, blob, (size_t)size)) fail(f, EFAULT);
        else if (result < 0) fail(f, error);
        else done(f, 0);
        return;
    }
    case 54: // ioctl: nothing here is a terminal, and launchd's sockets are pretend
        if (fd_path(a) && strcmp(fd_path(a), "socket") == 0) done(f, 0); else fail(f, ENOTTY);
        return;
    case 428: { // audit_session_self: the port of the root login session (macOS)
        mach_port_t port = MACH_PORT_NULL;
        if (!P->managed) break;
        if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port) != KERN_SUCCESS ||
            mach_port_insert_right(mach_task_self(), port, port, MACH_MSG_TYPE_MAKE_SEND) != KERN_SUCCESS)
            fail(f, ENOMEM);
        else done(f, port);
        return;
    }
    case 97: { // socket: launchd sets up the loopback network and listens for services
        if (!P->managed) break;
        int fd = g_fd_count < MAX_FDS ? open("/dev/null", O_RDWR) : -1;
        if (fd < 0) { fail(f, EMFILE); return; }
        ik_log("  pretend socket %d\n", fd);
        P->fd_inherited[g_fd_count] = false;
        strlcpy(g_fd_paths[g_fd_count], "socket", sizeof g_fd_paths[0]);
        g_fds[g_fd_count++] = fd;
        done(f, (uint64_t)fd);
        return;
    }
    case 98: if (!P->managed) break; fail(f, ECONNREFUSED); return; // connect
    case 147: if (!P->managed) break; done(f, 1); return; // setsid: its session is its own number
    case 195: done(f, 0); return; // setrlimit: the limits are the app's
    case 199: { // lseek
        off_t at = owns_fd(a) ? lseek((int)a, (off_t)b, (int)c) : -1;
        if (!owns_fd(a)) fail(f, EBADF); else if (at < 0) fail(f, errno); else done(f, (uint64_t)at);
        return;
    }
    case 344: { // getdirentries64(fd, buffer, size, position)
        static uint8_t entries[8192];
        int64_t position = 0;
        size_t room = c < sizeof entries ? (size_t)c : sizeof entries;
        if (!owns_fd(a)) { fail(f, EBADF); return; }
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        ssize_t n = syscall(344, (int)a, entries, room, &position);
#pragma clang diagnostic pop
        if (n < 0) fail(f, errno);
        else if ((n && !copy_out(b, entries, (size_t)n)) ||
                 (f->x[3] && !copy_out(f->x[3], &position, sizeof position))) fail(f, EFAULT);
        else done(f, (uint64_t)n);
        return;
    }
    case 216: guest_open(f, guest_string(a), (int)b, (int)f->x[4]); return;       // open_dprotected_np
    case 441: guest_open(f, guest_string(a), (int)f->x[3], (int)f->x[4]); return; // guarded_open_np
    case 466: case 470: { // faccessat, fstatat64
        const char *full = path_at(a, b);
        ik_log("  path: %s\n", full);
        ik_file_answer found;
        int error = num == 466 ? on_file(IK_ACCESS, full, NULL, (uint32_t)c & R_OK, &found)
                               : on_file(IK_STAT, full, NULL, 0, &found);
        if (error) fail(f, -error);
        else if (num == 466) done(f, 0);
        else guest_stat(f, 0, &found.st, c);
        return;
    }
    // What only process 1 asks for. There is one app underneath, so its memory
    // limits, coalitions (groups of processes) and personas (user identities)
    // are bookkeeping that Brew agrees to and does nothing with.
    case 15: case 16: case 34: case 123: case 124: case 467: case 468: // chmod, chown, chflags and relatives
    case 12: case 36: case 82: case 96: // chdir (paths are absolute), sync, setpgid, setpriority
    case 50: case 80: case 23: case 181: case 182: case 183: // setlogin, setgroups, setuid, setgid, setegid, seteuid
    case 104: case 105: case 106: // bind, setsockopt, listen
    case 552: // record_system_event
    case 159: case 167: case 322: case 358: // unmount, mount, iopolicysys, setaudit_addr
    case 440: case 446: case 510: case 532: // memorystatus_control, proc_rlimit_control, coalition limits
        if (!P->managed) break;
        ik_log("  acknowledged\n");
        done(f, 0);
        return;
    case 37: // kill: only stand-ins, which have ended
        if (!P->managed) break;
        ik_log("  signal %llu for %lld ignored\n", (unsigned long long)b, (long long)(int)a);
        if (is_stand_in(a) && (g_stand_in_state[a - STAND_IN_FIRST] == RUNNING || g_stand_in_state[a - STAND_IN_FIRST] == APP) && (b == 9 || b == 15))
            tell_launchd((int)a, (int)b); // ended by that signal
        if (is_stand_in(a)) done(f, 0); else fail(f, ESRCH);
        return;
    case 60: if (!P->managed) break; done(f, 022); return; // umask
    case 39: if (!P->managed) break; done(f, P->first_process ? 0 : 1); return;   // getppid
    case 458: { // coalition(operation, *id, flags): 1 creates
        static uint64_t next = 100;
        if (!P->managed) break;
        ik_log("  coalition operation %llu\n", (unsigned long long)a);
        if (a == 1) { next++; if (!copy_out(b, &next, sizeof next)) { fail(f, EFAULT); return; } }
        done(f, 0);
        return;
    }
    case 459: { // coalition_info(flavor, *id, buffer, *size): 1 is resource usage
        uint64_t size = 0;
        static const uint8_t zero[2048];
        if (!P->managed) break;
        ik_log("  coalition info %llu\n", (unsigned long long)a);
        if (a == 1 && copy_in(&size, f->x[3], sizeof size) && size <= sizeof zero) copy_out(c, zero, (size_t)size);
        done(f, 0);
        return;
    }
    case 494: persona_call(f); return;
    case 220: case 228: case 461: { // getattrlist(path, ...), fgetattrlist(fd, ...), getattrlistbulk(fd, ...)
        // (what, list, buffer, size, options): details of files, for those that may see them
        static uint8_t details[32768];
        uint8_t list[24]; // struct attrlist
        size_t size = f->x[3] < sizeof details ? (size_t)f->x[3] : sizeof details;
        if (!P->sees_system) break;
        if (!copy_in(list, b, sizeof list)) { fail(f, EFAULT); return; }
        const char *path = num == 220 ? guest_string(a) : fd_path(a), *real = NULL;
        ik_log("  path: %s\n", path ? path : "?");
        if (num == 220 && !(real = host_path(path))) { fail(f, ENOENT); return; }
        if (num != 220 && !owns_fd(a)) { fail(f, EBADF); return; }
        static char asked[1024], stood_for[1024]; // the two above may be overwritten by the next question
        strlcpy(asked, path ? path : "", sizeof asked);
        const char *of = real ? real : path ? host_path(path) : NULL;
        strlcpy(stood_for, of ? of : "", sizeof stood_for);
        const int lent = num == 220 ? lent_file(path) : LENT_NONE;
        if (lent < 0 && lent != LENT_NONE) { fail(f, -lent); return; }
        const bool top = num == 220 && strcmp(asked, "/") == 0; // which disk iOS is on: not the one of Brew's folder
        if (top) real = "/";
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        int result = lent >= 0 ? (int)syscall(228, lent, list, details, size, f->x[4])
                     : num == 220 ? (int)syscall(220, real, list, details, size, f->x[4])
                                  : (int)syscall((int)num, (int)a, list, details, size, f->x[4]);
        if (top && result < 0 && (errno == EPERM || errno == EACCES)) result = (int)syscall(220, stood_for, list, details, size, f->x[4]);
#pragma clang diagnostic pop
        uint32_t common;
        memcpy(&common, list + 4, sizeof common);
        if (result >= 0 && num != 461 && (common & WANTS_FULL_PATH)) {
            static char lent_from[1024]; // iOS names the file that was lent, which is somewhere else
            if (lent >= 0 && fcntl(lent, F_GETPATH, lent_from) == 0) strlcpy(stood_for, lent_from, sizeof stood_for);
            rename_details(details, size, asked, stood_for);
        }
        if (lent >= 0) { int error = errno; close(lent); errno = error; }
        if (result < 0) fail(f, errno);
        else if (size && !copy_out(c, details, size)) fail(f, EFAULT);
        else done(f, (uint64_t)result);
        return;
    }
    case 345: case 346: { // statfs64(path, out), fstatfs64(fd, out)
        struct statfs st;
        const char *path = num == 345 ? guest_string(a) : fd_path(a), *real = NULL;
        if (!P->sees_system) break;
        if (path) {
            ik_log("  path: %s\n", path);
            real = strcmp(path, "/") == 0 ? "/" : host_path(path);
        }
        const int lent = real && num == 345 ? lent_file(path) : LENT_NONE;
        int result = !real ? -1 : lent >= 0 ? fstatfs(lent, &st) : lent != LENT_NONE ? -1 : statfs(real, &st);
        int error = errno;
        if (lent >= 0) close(lent);
        if (!real) fail(f, num == 345 ? ENOENT : EBADF);
        else if (lent < 0 && lent != LENT_NONE) fail(f, -lent);
        else if (result) fail(f, error);
        else if (!copy_out(b, &st, sizeof st)) fail(f, EFAULT);
        else done(f, 0);
        return;
    }
    case 347: { // getfsstat64(list, size, flags): the disks; without a list, how many
        static struct statfs disks[64];
        if (!P->managed || P->first_process) break;
        uint64_t room = a ? b : 0;
        if (room > sizeof disks) room = sizeof disks;
        int n = getfsstat(a ? disks : NULL, (int)room, MNT_NOWAIT);
        if (n < 0) fail(f, errno);
        else if (a && n && !copy_out(a, disks, (size_t)n * sizeof disks[0])) fail(f, EFAULT);
        else done(f, (uint64_t)n);
        return;
    }
    case 286: fail(f, ESRCH); return; // pthread_getugid_np: this thread has no user of its own
    case 89: if (!P->managed) break; done(f, MAX_FDS); return; // getdtablesize
    case 116: { // gettimeofday(time, zone, *mach_time)
        // The last one is the clock's own count at that moment. mach_get_times asks for it now and
        // then, when the time on iOS's shared page is too old, and crashes on purpose if it is 0.
        struct timeval now;
        uint64_t before, count;
        static const struct timezone none;
        int tries = 0;
        do { // again if this thread was held up in between: the two must belong together
            before = mach_absolute_time();
            gettimeofday(&now, NULL);
            count = mach_absolute_time();
        } while (count - before > 240 && ++tries < 5); // 10 us on a phone
        count = before + (count - before) / 2;
        if ((a && !copy_out(a, &now, sizeof now)) || (b && !copy_out(b, &none, sizeof none)) ||
            (c && !copy_out(c, &count, sizeof count))) fail(f, EFAULT);
        else done(f, 0);
        return;
    }
    case 117: { // getrusage
        static const struct rusage none;
        if (b && !copy_out(b, &none, sizeof none)) fail(f, EFAULT); else done(f, 0);
        return;
    }
    case 194: { // getrlimit(resource, out)
        struct rlimit limit;
        if (getrlimit((int)(a & 0xFF), &limit)) fail(f, errno);
        else if (!copy_out(b, &limit, sizeof limit)) fail(f, EFAULT);
        else done(f, 0);
        return;
    }
    case 266: case 267: { // shm_open(name, flags, mode), shm_unlink(name)
        char name[96] = "/data/.shm-";
        const char *wanted = guest_string(a);
        size_t at = strlen(name);
        for (; *wanted && at < sizeof name - 1; wanted++) name[at++] = *wanted == '/' ? '_' : *wanted;
        name[at] = 0;
        ik_log("  shared memory %s\n", name);
        if (num == 266) guest_open(f, name, (int)b, (int)c | 0600);
        else {
            int error = on_file(IK_UNLINK, name, NULL, 0, NULL);
            if (error) fail(f, -error); else done(f, 0);
        }
        return;
    }
    case 294: { // shared_region_check_np(uint64_t *base): "already mapped, here"
        uint64_t base = (uint64_t)cache_base(P->copy);
        if (!base) fail(f, ENOMEM);
        else if (a == ~0ull) done(f, 0);
        else if (!copy_out(a, &base, sizeof base)) fail(f, EFAULT);
        else done(f, 0);
        return;
    }
    case 202: { // sysctl(mib, count, oldp, oldlenp, newp, newlen)
        int mib[12];
        if (b == 0 || b > 12 || !copy_in(mib, a, (size_t)b * sizeof mib[0])) { fail(f, EINVAL); return; }
        ik_log("  mib: %d.%d\n", mib[0], b > 1 ? mib[1] : 0);
        if (b == 2 && mib[0] == 0 && mib[1] == 3) {
            guest_name_to_mib(f, f->x[4], f->x[5], c, f->x[3]);
            return;
        }
        guest_sysctl(f, mib, (size_t)b, NULL, c, f->x[3], f->x[4]);
        ik_log("  answered %llu\n", (unsigned long long)f->x[0]);
        return;
    }
    case 274: { // sysctlbyname(name, namelen, oldp, oldlenp, newp, newlen)
        const char *name = guest_string(a);
        ik_log("  name: %s\n", name);
        guest_sysctl(f, NULL, 0, name, c, f->x[3], f->x[4]);
        return;
    }
    case 242: { // fsctl(path, command, data, options): one question about iOS's own files, whether they came later
        uint8_t data[16];
        const char *path = guest_string(a), *real = P->sees_system && (uint32_t)b == 0xc0104a66 ? host_path(path) : NULL;
        ik_log("  path: %s, command 0x%x\n", path, (uint32_t)b);
        if (!real) { fail(f, ENOTSUP); return; }
        if (!copy_in(data, c, sizeof data)) { fail(f, EFAULT); return; }
        if (fsctl(real, (unsigned long)(uint32_t)b, data, (unsigned)f->x[3]) != 0) { fail(f, errno); return; }
        if (copy_out(c, data, sizeof data)) done(f, 0); else fail(f, EFAULT);
        return;
    }
    case 10: case 136: case 137: { // unlink, mkdir, rmdir: inside /data only
        const char *path = guest_string(a);
        ik_log("  path: %s\n", path);
        if (!is_data(path)) { fail(f, EPERM); return; }
        int error = on_file(num == 10 ? IK_UNLINK : num == 137 ? IK_RMDIR : IK_MKDIR, path, NULL, (uint32_t)b, NULL);
        if (error) fail(f, -error); else done(f, 0);
        return;
    }
    case 128: case 465: case 488: { // rename, renameat, renameatx_np(folder, from, folder, to, flags): in our data
        char from[1024];
        uint32_t how = num == 488 ? (uint32_t)f->x[4] : 0; // 2 swaps the two, 4 refuses to replace
        if (num != 128 && !P->managed) break;
        strlcpy(from, num == 128 ? guest_string(a) : path_at(a, b), sizeof from);
        const char *to = num == 128 ? guest_string(b) : path_at(c, f->x[3]);
        if (!is_data(from) || !is_data(to)) { fail(f, EPERM); return; }
        int error = -on_file(IK_RENAME, from, to, how, NULL);
        ik_log("  path: %s, was %s: %s\n", to, from, error ? strerror(error) : "ok");
        if (error) fail(f, error); else done(f, 0);
        return;
    }
    case 201: // ftruncate
        if (!owns_fd(a) || !is_data(fd_path(a))) fail(f, EBADF);
        else if (ftruncate((int)a, (off_t)b)) fail(f, errno);
        else done(f, 0);
        return;
    case 42: { // pipe: the two descriptors come back in x0 and x1
        int ends[2];
        if (g_fd_count + 2 > MAX_FDS || pipe(ends)) { fail(f, EMFILE); return; }
        for (int i = 0; i < 2; i++) {
            strlcpy(g_fd_paths[g_fd_count], "pipe", sizeof g_fd_paths[0]);
            P->fd_inherited[g_fd_count] = false;
            g_fds[g_fd_count++] = ends[i];
        }
        done(f, (uint64_t)ends[0]);
        f->x[1] = (uint64_t)ends[1];
        return;
    }
    case 244: spawn(f, a, b, c, f->x[3]); return; // posix_spawn(pid, path, desc, argv, envp)
    case 90: // dup2: the guest's 0..2 are virtual, so the app's own are left alone
        if (!owns_fd(a) || b > 2) fail(f, EBADF); else done(f, b);
        return;
    // The real pid: libraries compare it with the pid in the kernel's audit
    // token. (It is never 1, which dyld would take to mean it is booting.)
    // launchd insists on being 1, so everything in its process but dyld is told so.
    case 20:  done(f, P->managed && !ik_in_dyld(f->lr) ? (uint64_t)P->pid : (uint64_t)getpid()); return;
    case 24: case 25: done(f, P->managed ? P->uid : 501); return;
    case 43: case 47: // getegid, getgid
        if (!P->managed) break;
        done(f, P->uid);
        return;
    case 55: // reboot
        ik_log("  asked to reboot (flags 0x%llx): stopping it instead\n", (unsigned long long)a);
        ik_exit_guest(-5);
    case 327: done(f, 0); return;
    case 372: { // thread_selfid: iOS checks it against who holds a lock
        uint64_t id = 1;
        pthread_threadid_np(NULL, &id);
        done(f, id);
        return;
    }
    case 500: { // getentropy(buffer, length <= 256)
        uint8_t random[256];
        if (b > sizeof random) { fail(f, EINVAL); return; }
        arc4random_buf(random, (size_t)b);
        if (!copy_out(a, random, (size_t)b)) fail(f, EFAULT);
        else done(f, 0);
        return;
    }
    default:
        break;
    }
    if (P->shell && num >= 0 && num < 600) { // once each, also after its other calls are no longer logged
        static _Atomic bool told[600];
        const bool hushed = ik_hush(atomic_exchange(&told[num], true));
        ik_log("[%d] SpringBoard makes call %lld, which Brew does not know\n", P->number, (long long)num);
        ik_hush(hushed);
    }
    ik_log("  unimplemented\n");
    fail(f, ENOSYS);
}

// Faults that are part of running the guest: a first touch of a cache page, or
// one of the `brk` instructions that stand in for svc and mrs in cache code.
static bool on_guest_fault(int sig, void *address, void *context) {
    ucontext_t *uc = context;
    if (sig != SIGTRAP) return cache_fill((uint64_t)address);

    uint64_t pc = uc->uc_mcontext->__ss.__pc;
    bool patched_code = (pc >= (uint64_t)cache_base(P->copy) && pc - (uint64_t)cache_base(P->copy) < cache_span()) ||
                        (pc >= (uint64_t)g_dyld.rx && pc - (uint64_t)g_dyld.rx < g_dyld.size) ||
                        (pc >= (uint64_t)g_main.rx && pc - (uint64_t)g_main.rx < g_main.size);
    if (!patched_code) return false;
    uint32_t imm = (*(const uint32_t *)pc >> 5) & 0xFFFF;
    if ((imm & ~0x1Fu) == CACHE_BRK_TSD) {
        uint32_t reg = imm & 0x1F;
        if (reg < 29) uc->uc_mcontext->__ss.__x[reg] = ik_guest_tsd;
        else if (reg == 29) uc->uc_mcontext->__ss.__fp = ik_guest_tsd;
        else uc->uc_mcontext->__ss.__lr = ik_guest_tsd;
    } else if (imm == CACHE_BRK_SVC) {
        ik_frame f;
        for (int i = 0; i < 18; i++) f.x[i] = uc->uc_mcontext->__ss.__x[i];
        f.lr = uc->uc_mcontext->__ss.__lr;
        f.nzcv = uc->uc_mcontext->__ss.__cpsr & 0xF0000000u;
        t_guest_fp = uc->uc_mcontext->__ss.__fp;
        dyld_syscall(&f);
        for (int i = 0; i < 18; i++) uc->uc_mcontext->__ss.__x[i] = f.x[i];
        uc->uc_mcontext->__ss.__cpsr = (uint32_t)((uc->uc_mcontext->__ss.__cpsr & 0x0FFFFFFFu) |
                                                  (f.nzcv & 0xF0000000u));
    } else {
        return false; // the guest's own trap
    }
    uc->uc_mcontext->__ss.__pc = pc + 4;
    return true;
}

// The stack dyld expects from the kernel:
// mach_header, argc, argv..., 0, envp..., 0, apple..., 0.
// The apple strings carry values the XNU loader hands to every process;
// libpthread aborts without a pointer munging token.
static uint8_t *dyld_stack(uint8_t *stack) {
    enum { AREA = 6144 };
    char *strings = (char *)(stack + STACK_BYTES - AREA);
    char *end = (char *)(stack + STACK_BYTES);
    static char text[7][160];
    uint64_t random[5];
    arc4random_buf(random, sizeof random);
    snprintf(text[0], sizeof text[0], "executable_path=%s", P->exec_path);
    snprintf(text[1], sizeof text[1], "ptr_munge=0x%llx", (unsigned long long)(random[0] | 1));
    snprintf(text[2], sizeof text[2], "stack_guard=0x%llx", (unsigned long long)(random[1] & ~0xffull));
    snprintf(text[3], sizeof text[3], "malloc_entropy=0x%llx,0x%llx", (unsigned long long)random[2],
             (unsigned long long)random[3]);
    snprintf(text[4], sizeof text[4], "main_stack=0x%llx,0x%x,0x%llx,0x%x", (unsigned long long)g_stack_top,
             STACK_BYTES, (unsigned long long)stack, STACK_BYTES);
    snprintf(text[5], sizeof text[5], "th_port=0x%x", mach_thread_self());

    // The allocator in system services seeds itself from this and aborts if the
    // kernel did not supply it.
    snprintf(text[6], sizeof text[6], "executable_boothash=%016llx%016llx%016llx%016llx",
             (unsigned long long)random[4], (unsigned long long)random[0] + 1,
             (unsigned long long)random[2] + 1, (unsigned long long)random[1] + 1);
    uint64_t *sp = (uint64_t *)(stack + STACK_BYTES - AREA - 48 * 8);
    int n = 0;
    sp[n++] = (uint64_t)g_main.header;
    sp[n++] = (uint64_t)P->argc;
    char *at = strings;
    for (int i = 0; i < P->argc; i++) {
        sp[n++] = (uint64_t)at;
        at += strlcpy(at, P->args[i], (size_t)(end - at)) + 1;
    }
    sp[n++] = 0;
    for (int i = 0; i < 2; i++) {
        if (!P->env[i][0]) continue;
        sp[n++] = (uint64_t)at;
        at += strlcpy(at, P->env[i], (size_t)(end - at)) + 1;
    }
    for (int i = 0; i < 12; i++) {
        if (!P->more_env[i][0]) continue;
        sp[n++] = (uint64_t)at;
        at += strlcpy(at, P->more_env[i], (size_t)(end - at)) + 1;
    }
    sp[n++] = 0;
    for (int i = 0; i < 7; i++) {
        sp[n++] = (uint64_t)at;
        at += strlcpy(at, text[i], (size_t)(end - at)) + 1;
    }
    sp[n++] = 0;
    return (uint8_t *)sp;
}

// Loads dyld, the program and a cache copy for `p`, ready to run.
static bool process_load(process *p, const char *dyld_path) {
    p->copy = cache_new();
    if (p->copy < 0) { ik_log("no room for another process\n"); return false; }
    if (!ik_load(dyld_path, &p->dyld, true) || !ik_load(p->main_path, &p->main, true)) return false;
    p->stack = mmap(NULL, STACK_BYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    p->tsd = calloc(1, 1u << 14);
    if (p->stack == MAP_FAILED || !p->tsd) { ik_log("out of memory\n"); return false; }
    pthread_mutex_init(&p->wq_lock, NULL);
    pthread_cond_init(&p->wq_wake, NULL);
    p->wq_qos = 4;
    p->stack_top = (uint64_t)p->stack + STACK_BYTES;
    ik_note_image("dyld", p->dyld.rx, p->dyld.size);
    ik_note_image("main", p->main.rx, p->main.size);
    ik_log("main at %p\n", (void *)p->main.rx);
    ik_note_image("cache", cache_base(p->copy), cache_span());
    ik_log("process %d: %s, cache at %p\n", p->number, p->args[0], cache_base(p->copy));
    return true;
}

// usermanagerd's list of users and their personas (identities such as "work").
// The program is run once with --init to make it, as on a new iPhone. Should that
// not work here, an empty list in the format the program reads keeps it going.
#define PERSONAS "/private/var/keybags/persona.kb"
#define SESSIONS "/private/var/keybags/usersession.kb"

static void write_empty_personas(void) {
    static const char empty[] =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
        "<plist version=\"1.0\"><dict>\n"
        "<key>UsePersonaManifestVersion</key><integer>1</integer>\n"
        "<key>UsePersonaGenerationID</key><integer>1</integer>\n"
        "<key>UserPersonaDictionary</key><dict/>\n"
        "</dict></plist>\n";
    int fd = open(host_path(PERSONAS), O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0) return;
    write(fd, empty, sizeof empty - 1);
    close(fd);
    ik_log("  wrote an empty list of personas for it to fill\n");
}

static void process_ended(process *p, int code) {
    ik_mute_log(false);
    ik_hush(false);
    ik_log("process %d ended with code %d\n", p->number, code);
    // Its files stay open, as its other threads may still be at them, but not locked: it may be started again.
    for (int i = 0; p->managed && i < p->fd_count; i++) {
        struct flock whole = { .l_type = F_UNLCK, .l_whence = SEEK_SET };
        if (p->fd_inherited[i]) continue;
        flock(p->fds[i], LOCK_UN);
        fcntl(p->fds[i], 90 /* F_OFD_SETLK */, &whole);
    }
    pthread_mutex_lock(&g_exit_lock);
    p->exit_code = code;
    p->finished = true;
    pthread_cond_broadcast(&g_exit_wake);
    pthread_mutex_unlock(&g_exit_lock);
    sh_member *member = p->managed ? sh_member_with(S, p->pid) : NULL;
    if (member) {
        member->exit_code = code;
        member->finished = 1;
    }
    if (g_remote.ended && p->managed) g_remote.ended(p->pid, code);
    if (p->boot_task) ik_log("boot task %s ended\n", p->exec_path); // launchd has gone on long ago
    else if (p->managed && !p->first_process) tell_launchd(p->pid, (code & 0xFF) << 8);
}

// Runs `p` on the calling thread until its main thread exits or faults.
static void process_run(process *p) {
    P = p;
    p->main_thread = pthread_self();
    ik_set_guest_tsd((uint64_t)p->tsd); // until dyld installs its own
    const uint64_t regs[6] = { 0 };
    int code = run_guest(p->dyld.entry, dyld_stack(p->stack), regs);
    if (p->main_left) {
        ik_log("process %d: main thread ended, worker threads carry on\n", p->number);
        return;
    }
    process_ended(p, code);
}

static char g_dyld_path[1024];

static void *helper_whereabouts(void *unused) {
    (void)unused;
    for (int i = 1; i <= 30; i++) {
        sleep(10);
        log_work();
        if (i == 5) log_whereabouts();
    }
    return NULL;
}

static void *child_main(void *context) {
    process *p = context;
    t_main = true;
    // The service reads what its boot task writes, so it starts after it.
    for (int i = 0; p->managed && !p->boot_task && i < g_process_count; i++) {
        const process *task = g_processes[i];
        if (!task->boot_task || strcmp(task->exec_path, p->exec_path) != 0) continue;
        for (int tries = 0; tries < 200 && !task->finished; tries++) usleep(100000);
        ik_log("process %d: its boot task %s\n", p->number, task->finished ? "is done" : "takes too long, starting anyway");
    }
    process_run(p);
    return NULL;
}

// /programs/<name> is the file <name>.macho beside the parent program.
// The one boot task whose work we do. launchd shares a block of memory with it,
// sized for iOS's list of services, and expects the list to be read into it.

// The ports a program is started with. struct _posix_spawn_args_desc holds the
// size and address of the attributes, the file actions, then the port actions;
// those are a room, a count, and {type, mask, port, behavior, flavor, which}.
enum { PORT_SPECIAL = 0, PORT_REGISTERED = 4 };
static mach_port_t spawn_port(uint64_t desc_at, uint32_t type, uint32_t which) {
    uint64_t ports[2] = { 0 };
    int32_t head[2] = { 0 }; // room, count
    if (!desc_at || !copy_in(ports, desc_at + 32, sizeof ports) || ports[0] < sizeof head ||
        !copy_in(head, ports[1], sizeof head) || head[1] <= 0) return MACH_PORT_NULL;
    // The size covers the entries in use, not the room for more.
    size_t stride = (size_t)(ports[0] - sizeof head) / (size_t)head[1];
    if (stride < 20 || stride > 64) {
        ik_log("    port actions of an unexpected size: %llu bytes, %d of %d\n", (unsigned long long)ports[0],
               head[1], head[0]);
        stride = 24;
    }
    mach_port_t found = MACH_PORT_NULL;
    for (int i = 0; i < head[1] && i < 16; i++) {
        uint32_t action[6] = { 0 };
        if (!copy_in(action, ports[1] + sizeof head + (uint64_t)i * stride, stride < 24 ? stride : 24)) break;
        ik_log("    port action type %u mask %u port 0x%x which %u\n", action[0], action[1], action[2], action[5]);
        if (action[0] == type && !found && (type != PORT_SPECIAL || action[5] == which || action[1] == which))
            found = action[2];
    }
    return found;
}

static void load_service_list(uint64_t desc_at) {
    mach_port_t memory = spawn_port(desc_at, PORT_REGISTERED, 0);
    struct stat st;
    int fd = open(SERVICE_LIST, O_RDONLY);
    if (fd < 0 || fstat(fd, &st) || !memory) {
        ik_log("  service list: %s\n", fd < 0 ? strerror(errno) : "no port for the shared memory");
        if (fd >= 0) close(fd);
        return;
    }
    size_t page = (size_t)getpagesize(), size = ((size_t)st.st_size + page - 1) & ~(page - 1);
    vm_address_t at = 0;
    kern_return_t kr = vm_map(mach_task_self(), &at, size, 0, VM_FLAGS_ANYWHERE, memory, 0, FALSE,
                              VM_PROT_READ | VM_PROT_WRITE, VM_PROT_READ | VM_PROT_WRITE, VM_INHERIT_NONE);
    ssize_t got = -1;
    if (kr == KERN_SUCCESS) {
        got = pread(fd, (void *)at, (size_t)st.st_size, 0);
        vm_deallocate(mach_task_self(), at, size);
    }
    close(fd);
    ik_log("  service list: %lld of %lld bytes read in (map %d)\n", (long long)got, (long long)st.st_size, kr);
}

// iOS's users, whose groups have the same names and numbers, and their folders in
// /var: from Apple's own list, "files" in its open source, master.passwd.iPhone.
static const struct { const char *name; uint32_t id; const char *home; } g_users[] = {
    { "root", 0, "root" }, { "daemon", 1, "root" }, { "mobile", 501, "mobile" },
    { "_networkd", 24, "networkd" }, { "_wireless", 25, "wireless" },
    { "_installd", 33, "installd" }, { "_neagent", 34, "empty" },
    { "_ifccd", 35, "empty" }, { "_securityd", 64, "empty" },
    { "_mdnsresponder", 65, "empty" }, { "_sshd", 75, "empty" },
    { "_unknown", 99, "empty" }, { "_usbmuxd", 213, "db/lockdown" },
    { "_distnote", 241, "empty" }, { "_astris", 245, "db/astris" },
    { "_ondemand", 249, "db/ondemand" }, { "_findmydevice", 254, "db/findmydevice" },
    { "_datadetectors", 257, "db/datadetectors" }, { "_captiveagent", 258, "empty" },
    { "_analyticsd", 263, "db/analyticsd" }, { "_fpsd", 265, "db/fpsd" },
    { "_timed", 266, "db/timed" }, { "_gpsd", 267, "db/gpsd" },
    { "_reportmemoryexception", 269, "empty" }, { "_driverkit", 270, "empty" },
    { "_diskimagesiod", 271, "db/diskimagesiod" }, { "_logd", 272, "db/diagnostics" },
    { "_iconservices", 276, "empty" }, { "_rmd", 277, "db/rmd" },
    { "_accessoryupdater", 278, "db/accessoryupdater" }, { "_knowledgegraphd", 279, "db/knowledgegraphd" },
    { "_coreml", 280, "db/coreml" }, { "_sntpd", 281, "empty" },
    { "_trustd", 282, "empty" }, { "_mmaintenanced", 283, "db/mmaintenanced" },
    { "_darwindaemon", 284, "db/darwindaemon" }, { "_notification_proxy", 285, "empty" },
    { "_backboardd", 287, "empty" }, { "_avphidbridge", 288, "empty" },
    { "_launchservices", 290, "empty" }, { "_mobilegestalthelper", 293, "empty" },
    { "_eligibilityd", 297, "db/eligibilityd" }, { "_systemstatusd", 298, "empty" },
    { "_aonsensed", 300, "db/aonsensed" }, { "_modelmanagerd", 301, "db/modelmanagerd" },
    { "_reportsystemmemory", 302, "empty" }, { "_swtransparencyd", 303, "db/swtransparencyd" },
    { "_naturallanguaged", 304, "db/com.apple.naturallanguaged" }, { "_diagnosticservicesd", 307, "empty" },
};

static void write_users(void) {
    static const char *const files[] = { "/data/etc-master.passwd", "/data/etc-passwd", "/data/etc-group" };
    for (int kind = 0; kind < 3; kind++) {
        FILE *out = fopen(host_path(files[kind]), "w");
        if (!out) continue;
        for (size_t i = 0; i < sizeof g_users / sizeof g_users[0]; i++) {
            const char *name = g_users[i].name, *shell = name[0] == '_' || !strcmp(name, "daemon") ? "/usr/bin/false" : "/bin/sh";
            unsigned id = g_users[i].id;
            if (kind == 2) fprintf(out, "%s:*:%u:%s\n", id ? name : "wheel", id, id ? "" : "root");
            else fprintf(out, "%s:*:%u:%u:%s%s:/var/%s:%s\n", name, id, id, kind ? "" : ":0:0:", name, g_users[i].home, shell);
        }
        fclose(out);
    }
}

// Adds to one of the guest's settings files, and keeps what else is in it.
static bool add_settings(const char *file, CFDictionaryRef more) {
    static uint8_t bytes[1u << 16];
    CFMutableDictionaryRef settings = NULL;
    int fd = open(host_path(file), O_RDONLY);
    ssize_t n = fd < 0 ? 0 : read(fd, bytes, sizeof bytes);
    if (fd >= 0) close(fd);
    CFDataRef data = n > 0 && n < (ssize_t)sizeof bytes ? CFDataCreate(NULL, bytes, n) : NULL;
    CFPropertyListRef old = data ? CFPropertyListCreateWithData(NULL, data, kCFPropertyListImmutable, NULL, NULL) : NULL;
    if (data) CFRelease(data);
    if (n > 0 && !old) { ik_log("%s cannot be read; left alone\n", file); return false; }
    if (old && CFGetTypeID(old) == CFDictionaryGetTypeID()) settings = CFDictionaryCreateMutableCopy(NULL, 0, old);
    if (!settings) settings = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    const CFIndex count = CFDictionaryGetCount(more);
    const void *keys[16], *values[16];
    if (count <= 16) {
        CFDictionaryGetKeysAndValues(more, keys, values);
        for (CFIndex i = 0; i < count; i++) CFDictionarySetValue(settings, keys[i], values[i]);
    }
    CFDataRef made = CFPropertyListCreateData(NULL, settings, kCFPropertyListBinaryFormat_v1_0, 0, NULL);
    bool ok = false;
    if (made) {
        fd = open(host_path(file), O_WRONLY | O_CREAT | O_TRUNC, 0600);
        ok = fd >= 0 && write(fd, CFDataGetBytePtr(made), (size_t)CFDataGetLength(made)) == CFDataGetLength(made);
        if (fd >= 0) close(fd);
        CFRelease(made);
    }
    CFRelease(settings);
    if (old) CFRelease(old);
    return ok;
}

#define PREFERENCES "/data/private/var/mobile/Library/Preferences/"
#define MANAGED     "/data/private/var/Managed Preferences/mobile/" // as from a company's profile: programs do not change these

static CFMutableDictionaryRef new_settings(void) {
    return CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
}

// backboardd takes it that the Apple logo is on the screen since the phone was switched on,
// and keeps the window server from changing the screen until SpringBoard has started. It has
// a setting for doing without the logo. The setting's key is in a framework: one of these.
static void hide_boot_logo(void) {
    CFMutableDictionaryRef settings = new_settings();
    CFDictionarySetValue(settings, CFSTR("BKHideAppleLogoOnLaunch"), kCFBooleanTrue);
    CFDictionarySetValue(settings, CFSTR("hideAppleLogoOnLaunch"), kCFBooleanTrue);
    const bool ok = add_settings(PREFERENCES "com.apple.backboardd.plist", settings);
    ik_log("backboardd is told to do without the Apple logo: %s\n", ok ? "ok" : strerror(errno));
    CFRelease(settings);
}

static void put_number(CFMutableDictionaryRef settings, CFStringRef key, int value) {
    CFNumberRef number = CFNumberCreate(NULL, kCFNumberIntType, &value);
    CFDictionarySetValue(settings, key, number);
    CFRelease(number);
}

// What a phone looks like that has been set up, so that SpringBoard goes to the Home Screen:
// the first greeting is over, the screen does not lock, pictures have eight bits a color, and
// nothing is left to move over from an older iOS. The keys are Apple's; which ones it takes
// is from iDroid (tools/fwprep/data.go).
static void ready_for_home_screen(void) {
    CFMutableDictionaryRef greeting = new_settings();
    static const char *const done[] = { "SetupDone", "SetupFinishedAllSteps", "ForceNoBuddy", "HSA2UpgradeMiniBuddy3Ran", "PaymentMiniBuddy4Ran" };
    for (size_t i = 0; i < sizeof done / sizeof done[0]; i++) {
        CFStringRef key = CFStringCreateWithCString(NULL, done[i], kCFStringEncodingUTF8);
        CFDictionarySetValue(greeting, key, kCFBooleanTrue);
        CFRelease(key);
    }
    CFDictionarySetValue(greeting, CFSTR("SetupState"), CFSTR("SetupUsingAssistant"));
    CFDictionarySetValue(greeting, CFSTR("Language"), CFSTR("en-US"));
    CFDictionarySetValue(greeting, CFSTR("Locale"), CFSTR("en_US"));
    put_number(greeting, CFSTR("SetupVersion"), 11);
    put_number(greeting, CFSTR("setupMigratorVersion"), 13);
    CFDateRef day = CFDateCreate(NULL, 800000000.0); // some day in 2026
    CFDictionarySetValue(greeting, CFSTR("SetupLastExit"), day);
    bool ok = add_settings(PREFERENCES "com.apple.purplebuddy.plist", greeting);

    CFMutableDictionaryRef home = new_settings(), global = new_settings();
    CFDictionarySetValue(home, CFSTR("SBDontLockEver"), kCFBooleanTrue);
    CFDictionarySetValue(global, CFSTR("CAEnableDeepFramebuffer"), kCFBooleanFalse);
    ok = add_settings(MANAGED "com.apple.springboard.plist", home) && ok;
    ok = add_settings(MANAGED ".GlobalPreferences.plist", global) && ok;

    char text[32] = "";
    size_t length = sizeof text;
    if (sysctlbyname("kern.osversion", text, &length, NULL, 0) == 0 && text[0]) {
        CFStringRef build = CFStringCreateWithCString(NULL, text, kCFStringEncodingUTF8);
        CFMutableDictionaryRef moved = new_settings(), result = new_settings(), kept = new_settings();
        CFDictionarySetValue(result, CFSTR("buildVersion"), build);
        CFDictionarySetValue(result, CFSTR("success"), kCFBooleanTrue);
        CFDictionarySetValue(kept, CFSTR("buildVersion"), build);
        CFDictionarySetValue(kept, CFSTR("EraseIsRapidReturnToService"), kCFBooleanFalse);
        CFDictionarySetValue(kept, CFSTR("SyntheticDidUpgrade"), kCFBooleanFalse);
        CFDictionarySetValue(moved, CFSTR("DMLastMigrationResults"), result);
        CFDictionarySetValue(moved, CFSTR("DMUserDataDisposition"), kept);
        CFDictionarySetValue(moved, CFSTR("LastSystemVersion"), build);
        ok = add_settings(PREFERENCES "com.apple.migration.plist", moved) && ok;
        CFRelease(moved); CFRelease(result); CFRelease(kept); CFRelease(build);
    } else ok = false;
    CFRelease(greeting); CFRelease(day); CFRelease(home); CFRelease(global);
    ik_log("settings of a phone that has been set up: %s\n", ok ? "ok" : "NOT all written");
}

// lsd keeps the list of apps in a file of its. When it was stopped in the middle of a change
// (every run ends that way), it leaves a note, and at its next start fills an empty list on
// the side without making anybody wait: SpringBoard then misses itself in it, which ends it.
// With Apple's own "recreate" file lsd starts over, and who asks waits until the list is done.
// It has to as well when Brew answers lsd's questions about the apps in another way than before.
#define APP_LIST_VERSION "3" // 2: programs for this device are known to fit it, 3: the disk they are on is found again
static void renew_app_list(void) {
    static const char daemons[] = "/private/var/mobile/Containers/Data/InternalDaemon";
    static const char *const notes[] = { "com.apple.LaunchServices.dirty", "com.apple.LaunchServices.syncInterrupted", "com.apple.LaunchServices.error" };
    DIR *folder = opendir(host_path(daemons));
    struct dirent *entry;
    while (folder && (entry = readdir(folder))) {
        if (entry->d_name[0] == '.') continue;
        int left = 0;
        char path[600];
        for (size_t i = 0; i < sizeof notes / sizeof notes[0]; i++) {
            snprintf(path, sizeof path, "%s/%s/Library/Caches/%s", daemons, entry->d_name, notes[i]);
            left += unlink(host_path(path)) == 0;
        }
        // Which of the services' folders is lsd's? The one with the list.
        bool has_list = false, current = false;
        snprintf(path, sizeof path, "%s/%s/Library/Caches", daemons, entry->d_name);
        DIR *caches = opendir(host_path(path));
        for (struct dirent *file; caches && (file = readdir(caches));)
            has_list |= strncmp(file->d_name, "com.apple.LaunchServices-", 25) == 0 && strstr(file->d_name, ".csstore");
        if (caches) closedir(caches);
        snprintf(path, sizeof path, "%s/%s/Library/Caches/brew.list-version", daemons, entry->d_name);
        char version[8] = "";
        int note = open(host_path(path), O_RDONLY);
        if (note >= 0) { current = read(note, version, sizeof version - 1) > 0 && strcmp(version, APP_LIST_VERSION) == 0; close(note); }
        if (!left && (!has_list || current)) continue;
        note = open(host_path(path), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (note >= 0) { write(note, APP_LIST_VERSION, strlen(APP_LIST_VERSION)); close(note); }
        snprintf(path, sizeof path, "%s/%s/Library/Caches/com.apple.launchservices.recreate", daemons, entry->d_name);
        const int fd = open(host_path(path), O_WRONLY | O_CREAT, 0644);
        ik_log("the list of apps %s, lsd makes a new one: %s\n", left ? "was left unfinished" : "is of an older Brew",
               fd < 0 ? strerror(errno) : "ok");
        if (fd >= 0) close(fd);
    }
    if (folder) closedir(folder);
}

static bool is_text(CFTypeRef value, CFStringRef text) {
    return value && CFGetTypeID(value) == CFStringGetTypeID() && CFEqual(value, text);
}

static void copy_text(CFTypeRef value, char *to, size_t room) {
    if (!value || CFGetTypeID(value) != CFStringGetTypeID() ||
        !CFStringGetCString(value, to, (CFIndex)room, kCFStringEncodingUTF8)) to[0] = 0;
}

// Fills in the program and arguments of a service from iOS's own description of
// it, the file launchd's list was made from.
static bool describe_service(const char *label, process *p) {
    char path[256];
    snprintf(path, sizeof path, "/System/Library/LaunchDaemons/%s.plist", label);
    static uint8_t bytes[1u << 16];
    int fd = open(path, O_RDONLY);
    ssize_t n = fd < 0 ? -1 : read(fd, bytes, sizeof bytes);
    if (fd >= 0) close(fd);
    if (n <= 0 || n == (ssize_t)sizeof bytes) return false;
    CFDataRef data = CFDataCreate(NULL, bytes, n);
    CFPropertyListRef plist = data ? CFPropertyListCreateWithData(NULL, data, kCFPropertyListImmutable, NULL, NULL) : NULL;
    if (plist && CFGetTypeID(plist) == CFDictionaryGetTypeID()) {
        CFArrayRef list = CFDictionaryGetValue(plist, CFSTR("ProgramArguments"));
        copy_text(CFDictionaryGetValue(plist, CFSTR("Program")), p->exec_path, sizeof p->exec_path);
        if (list && CFGetTypeID(list) == CFArrayGetTypeID())
            for (CFIndex i = 0; i < CFArrayGetCount(list) && p->argc < MAX_ARGS; i++)
                copy_text(CFArrayGetValueAtIndex(list, i), p->args[p->argc++], sizeof p->args[0]);
        if (!p->exec_path[0]) strlcpy(p->exec_path, p->args[0], sizeof p->exec_path);
        if (!p->argc) strlcpy(p->args[p->argc++], p->exec_path, sizeof p->args[0]);
        // launchd loads a service into its system domain if this names "System",
        // and into the user's if it is absent or names "iOSUser". It may do both.
        CFTypeRef session = CFDictionaryGetValue(plist, CFSTR("LimitLoadToSessionType"));
        p->for_system = is_text(session, CFSTR("System"));
        p->for_user = !session || is_text(session, CFSTR("iOSUser"));
        if (session && CFGetTypeID(session) == CFArrayGetTypeID())
            for (CFIndex i = 0; i < CFArrayGetCount(session); i++) {
                p->for_system |= is_text(CFArrayGetValueAtIndex(session, i), CFSTR("System"));
                p->for_user |= is_text(CFArrayGetValueAtIndex(session, i), CFSTR("iOSUser"));
            }
        char user[64] = "";
        copy_text(CFDictionaryGetValue(plist, CFSTR("UserName")), user, sizeof user);
        for (size_t i = 0; i < sizeof g_users / sizeof g_users[0]; i++)
            if (strcmp(user, g_users[i].name) == 0) p->uid = g_users[i].id;
        ik_log("  described by iOS: %s, user %s, for the %s\n", p->exec_path, user[0] ? user : "not given",
               p->for_system && p->for_user ? "system and the user" : p->for_system ? "system" : p->for_user ? "user" : "?");
    }
    if (plist) CFRelease(plist);
    if (data) CFRelease(data);
    return p->exec_path[0] == '/';
}

// The same for the two we know, should iOS not let the app read those files.
static bool known_service(const char *label, process *p) {
    if (strcmp(label, SHELL_LABEL) == 0) {
        strlcpy(p->exec_path, "/System/Library/CoreServices/SpringBoard.app/SpringBoard", sizeof p->exec_path);
        strlcpy(p->args[0], p->exec_path, sizeof p->args[0]);
        p->argc = 1;
        p->uid = 501; // mobile
        p->for_user = true;
        return true;
    }
    bool settings = strncmp(label, "com.apple.cfprefsd.", 19) == 0;
    if (!settings && strcmp(label, "com.apple.notifyd") != 0) return false;
    strlcpy(p->exec_path, settings ? "/usr/sbin/cfprefsd" : "/usr/sbin/notifyd", sizeof p->exec_path);
    strlcpy(p->args[0], p->exec_path, sizeof p->args[0]);
    if (settings) strlcpy(p->args[1], strstr(label, "agent") ? "agent" : "daemon", sizeof p->args[1]);
    p->argc = settings ? 2 : 1;
    return true;
}

// Loads and starts a program of launchd's; frees `p` if that fails early.
static bool launch(process *p, int pid, mach_port_t bootstrap) {
    p->managed = p->sees_system = true;
    p->pid = pid;
    p->bootstrap = bootstrap;
    p->persona = t_persona;
    p->persona_type = t_persona_type;
    p->number = g_process_count + 1;
    if (!bootstrap) ik_log("  launchd has offered no port yet\n");
    else {
        kern_return_t kr = mach_port_mod_refs(mach_task_self(), bootstrap, MACH_PORT_RIGHT_SEND, 1);
        if (kr) kr = mach_port_insert_right(mach_task_self(), bootstrap, bootstrap, MACH_MSG_TYPE_MAKE_SEND);
        if (kr) ik_log("  no right to send to that port: %d\n", kr);
    }
    if (g_process_count == MAX_PROCS || !process_load(p, g_dyld_path)) { free(p); return false; }
    enroll(p, getpid());
    g_processes[g_process_count++] = p;
    pthread_t host;
    if (pthread_create(&host, NULL, child_main, p)) return false;
    pthread_detach(host);
    ik_log("  started for real: %s as %d\n", p->exec_path, pid);
    return true;
}

// The services that run in a helper when there is one.
static bool lives_elsewhere(const char *label) {
    // These hardly have files of their own. They leave their places in Brew to backboardd,
    // whose pictures are shown here, and to the program that draws through it.
    return strcmp(label, "com.apple.notifyd") == 0 || strcmp(label, "com.apple.runningboardd") == 0 ||
           strcmp(label, "com.apple.configd") == 0;
}

// Hands a service to the helper instead of running it here. Frees `p`.
static bool launch_elsewhere(process *p, int pid, mach_port_t bootstrap) {
    static ik_service service; // under the lock
    memset(&service, 0, sizeof service);
    p->pid = service.pid = pid;
    p->number = service.number = 21 + S->members;
    p->persona = service.persona = t_persona;
    p->persona_type = service.persona_type = t_persona_type;
    service.argc = p->argc;
    service.uid = p->uid;
    memcpy(service.args, p->args, sizeof service.args);
    memcpy(service.env, p->env, sizeof service.env);
    strlcpy(service.label, p->label, sizeof service.label);
    strlcpy(service.exec_path, p->exec_path, sizeof service.exec_path);
    strlcpy(service.program, p->main_path, sizeof service.program);
    service.bootstrap = bootstrap;
    service.bootstrap_identity = sh_identity(S, getpid(), bootstrap);
    enroll(p, 0);
    free(p);
    bool sent = g_remote.start(&service);
    ik_log("  %s to a helper: %s as %d, number %d\n", sent ? "handed" : "COULD NOT be handed", service.exec_path, pid, service.number);
    return sent;
}

// In a helper: runs a service that Brew handed over.
bool ik_run_remote(const ik_service *service) {
    static pthread_mutex_t one = PTHREAD_MUTEX_INITIALIZER;
    _Static_assert(sizeof service->args == sizeof ((process *)0)->args && sizeof service->env == sizeof ((process *)0)->env,
                   "a service fits a process");
    process *p = calloc(1, sizeof *p);
    if (!p) return false;
    memcpy(p->args, service->args, sizeof p->args);
    memcpy(p->env, service->env, sizeof p->env);
    p->argc = service->argc;
    p->uid = service->uid;
    p->pid = service->pid;
    p->number = service->number;
    p->persona = service->persona;
    p->persona_type = service->persona_type;
    p->bootstrap = service->bootstrap;
    p->managed = p->sees_system = true;
    strlcpy(p->label, service->label, sizeof p->label);
    strlcpy(p->exec_path, service->exec_path, sizeof p->exec_path);
    strlcpy(p->main_path, service->program, sizeof p->main_path);
    sh_set_identity(S, getpid(), service->bootstrap, service->bootstrap_identity);
    pthread_mutex_lock(&one);
    P = p;
    static bool ready;
    strlcpy(g_dyld_path, "/usr/lib/dyld", sizeof g_dyld_path);
    if (!ready) {
        ready = cache_open();
        ik_fault_hook = on_guest_fault;
        mkdir(host_path("/data"), 0700);
        mkdir(host_path("/data/programs"), 0700);
        pthread_t teller;
        if (pthread_create(&teller, NULL, helper_whereabouts, NULL) == 0) pthread_detach(teller);
    }
    bool ok = ready && g_process_count < MAX_PROCS && process_load(p, g_dyld_path);
    if (ok) {
        g_processes[g_process_count++] = p;
        sh_member *m = sh_member_with(S, p->pid);
        if (m) m->real = getpid();
        ik_log("[%d] runs in helper process %d: %s\n", p->number, getpid(), p->exec_path);
        pthread_t host;
        ok = pthread_create(&host, NULL, child_main, p) == 0;
        if (ok) pthread_detach(host);
    }
    pthread_mutex_unlock(&one);
    return ok;
}

// In Brew: a helper's program has ended.
void ik_remote_ended(int pid, int code) {
    ik_log("the helper's program %d ended with code %d\n", pid, code);
    tell_launchd(pid, (code & 0xFF) << 8);
}

int ik_open_shared_file(const char *path, int flags, int mode) {
    if (!g_process_count) return -ENOENT;
    pthread_mutex_lock(&g_syscall_lock);
    process *was = P;
    P = g_processes[0]; // whose folder it is
    const char *real = is_data(path) || strncmp(path, "/etc/", 5) == 0 ? host_path(path) : NULL;
    int fd = real ? open(real, flags, mode) : -1, error = real ? errno : ENOENT;
    P = was;
    pthread_mutex_unlock(&g_syscall_lock);
    return fd < 0 ? -error : fd;
}

// launchd starts every service through xpcproxy, which becomes the service.
// Brew does xpcproxy's part and starts it directly, if its file is in Brew's
// folder. False if it is not there or does not start.
int ik_on_shared_file(int what, const char *path, const char *other, uint32_t how, ik_file_answer *answer) {
    if (!g_process_count) return -ENOENT;
    pthread_mutex_lock(&g_syscall_lock);
    process *was = P;
    P = g_processes[0]; // whose folder it is
    const bool two = what == IK_RENAME || what == IK_LINK || what == IK_CLONE;
    int result = (is_brews(path) || what == IK_CLONE) && (!two || is_data(other)) ? on_own_file(what, path, other, how, answer) : -EPERM;
    P = was;
    pthread_mutex_unlock(&g_syscall_lock);
    return result;
}

// What launchd wants a program's environment to be, when it starts one itself. The last one
// has what CoreFoundation tells the system's log copied to its error output, and so into ours.
static char g_spawn_env[12][160];
static void note_environment(uint64_t envp) {
    memset(g_spawn_env, 0, sizeof g_spawn_env);
    int n = 0;
    for (int i = 0; envp && i < 40; i++) {
        uint64_t at = 0;
        if (!copy_in(&at, envp + 8 * (uint64_t)i, sizeof at) || !at) break;
        const char *text = guest_string(at);
        ik_log("    environment: %s\n", text);
        if (n < 10 && strncmp(text, "XPC_SERVICE_NAME=", 17) != 0) strlcpy(g_spawn_env[n++], text, sizeof g_spawn_env[0]);
    }
    strlcpy(g_spawn_env[n], "CFLOG_FORCE_STDERR=YES", sizeof g_spawn_env[0]);
}

static bool start_service(const char *label, int pid, mach_port_t bootstrap) {
    bool elsewhere = g_remote.start && lives_elsewhere(label);
    if (g_process_count == MAX_PROCS && !elsewhere) return false;
    process *p = calloc(1, sizeof *p);
    if (!p) return false;
    strlcpy(p->main_path, g_main_path, sizeof p->main_path);
    char *slash = strrchr(p->main_path, '/');
    size_t stem = slash ? (size_t)(slash + 1 - p->main_path) : 0;
    const char *base = describe_service(label, p) || known_service(label, p) ? strrchr(p->exec_path, '/') + 1 : NULL;
    if (base) strlcpy(p->main_path + stem, base, sizeof p->main_path - stem);
    if (!base || access(p->main_path, R_OK) != 0) { free(p); return false; }
    // An ended program keeps its place until Brew closes, and there are only ten.
    for (int i = 0; i < g_process_count; i++) {
        if (strcmp(g_processes[i]->exec_path, p->exec_path) != 0 || !g_processes[i]->finished ||
            g_processes[i]->boot_task || !g_processes[i]->exit_code) continue; // a clean end may start again
        ik_log("  %s has already run and ended with code %d: not started again\n", p->exec_path, g_processes[i]->exit_code);
        free(p);
        return false;
    }
    snprintf(p->env[0], sizeof p->env[0], "XPC_SERVICE_NAME=%s", label);
    p->shell = strcmp(label, SHELL_LABEL) == 0;
    if (p->shell) memcpy(p->more_env, g_spawn_env, sizeof p->more_env);
    // Else it copies itself into the background, which cannot be done in an app.
    if (strcmp(base, "configd") == 0 && p->argc < MAX_ARGS) strlcpy(p->args[p->argc++], "-d", sizeof p->args[0]);
    // xpcproxy would ask launchd for this port, that of the service's own domain:
    // a look-up made in the system's does not find the user's services.
    strlcpy(p->label, label, sizeof p->label);
    bool user = p->for_user && !p->for_system;
    if (p->for_user && p->for_system) // in both: the system's comes first
        for (int i = 0; i < g_process_count; i++) user |= strcmp(g_processes[i]->label, label) == 0;
    if (!bootstrap) bootstrap = user && g_user_port ? g_user_port : g_launchd_port;
    ik_log("  its domain: %s, port 0x%x\n", bootstrap == g_user_port && bootstrap ? "user" : "system", bootstrap);
    return elsewhere ? launch_elsewhere(p, pid, bootstrap) : launch(p, pid, bootstrap);
}

// usermanagerd --init, if its lists do not exist yet. False if there is nothing to do.
// It asks launchd for services, and launchd answers nobody while it waits for a boot
// task. So launchd is told at once that it succeeded, and the two run side by side.
static bool start_boot_task(int pid) {
    if (access(host_path(PERSONAS), F_OK) == 0 && access(host_path(SESSIONS), F_OK) == 0) {
        static uint8_t bytes[1u << 16];
        int fd = open(host_path(PERSONAS), O_RDONLY);
        ssize_t n = fd < 0 ? -1 : read(fd, bytes, sizeof bytes);
        if (fd >= 0) close(fd);
        CFDataRef list = n > 0 ? CFDataCreate(NULL, bytes, n) : NULL;
        if (list) { gather_personas(list, 0); CFRelease(list); }
        return false;
    }
    if (g_process_count == MAX_PROCS) return false;
    process *p = calloc(1, sizeof *p);
    if (!p) return false;
    strlcpy(p->main_path, g_main_path, sizeof p->main_path);
    char *slash = strrchr(p->main_path, '/');
    size_t stem = slash ? (size_t)(slash + 1 - p->main_path) : 0;
    strlcpy(p->main_path + stem, "usermanagerd", sizeof p->main_path - stem);
    if (access(p->main_path, R_OK) != 0) { free(p); return false; }
    strlcpy(p->exec_path, "/usr/libexec/usermanagerd", sizeof p->exec_path);
    strlcpy(p->args[0], p->exec_path, sizeof p->args[0]);
    strlcpy(p->args[1], "--init", sizeof p->args[1]);
    p->argc = 2;
    p->boot_task = true;
    write_empty_personas();
    return launch(p, pid, g_launchd_port);
}

// The persona a program is to be started with.
static void note_persona(uint64_t desc_at) {
    uint64_t with[2] = { 0 }; // its size and address
    t_persona = 0;
    if (desc_at && copy_in(with, desc_at + 80, sizeof with) && with[0] >= 4 && with[0] < 4096)
        copy_in(&t_persona, with[1], sizeof t_persona);
    ik_log("    persona %u, kind wanted %u\n", t_persona, t_persona_type);
}

static void spawn(ik_frame *f, uint64_t pid_out, uint64_t path_at, uint64_t desc_at, uint64_t argv_at) {
    ik_hush(false); // always logged; dyld_syscall puts it back
    const char *path = guest_string(path_at);
    ik_log("  spawn: %s\n", path);
    if (P->first_process) {
        for (int i = 0; i < 6; i++) {
            uint64_t arg = 0;
            if (!argv_at || !copy_in(&arg, argv_at + (uint64_t)i * 8, sizeof arg) || !arg) break;
            ik_log("    argument %d: %s\n", i, guest_string(arg));
        }
        // For these two, success means "restart the device now". They are optional.
        if (strstr(guest_string(path_at), "/sysstatuscheck") || strstr(guest_string(path_at), "/deferred_install")) {
            ik_log("  not run: reported as missing, since its success asks for a reboot\n");
            fail(f, ENOENT);
            return;
        }
        if (g_stand_ins == STAND_IN_MAX) { fail(f, EAGAIN); return; }
        // launchd checks that a boot task is Apple's and carries the right name.
        char *name = g_stand_in_names[g_stand_ins];
        const char *program = guest_string(path_at), *base = strrchr(program, '/');
        base = base ? base + 1 : program;
        if (strcmp(base, "init_data_protection") == 0) strlcpy(name, "com.apple.seputil", 64);
        else if (strcmp(base, "xpcroleaccountd") == 0) strlcpy(name, "com.apple.xpc.roleaccountd", 64);
        else snprintf(name, 64, "com.apple.%s", base);
        if (strcmp(base, "launchd_cache_loader") == 0) load_service_list(desc_at);
        int slot = g_stand_ins++, pid = STAND_IN_FIRST + slot;
        if (strcmp(base, "xpcproxy") == 0) {
            char label[128] = "";
            uint64_t arg = 0;
            if (copy_in(&arg, argv_at + 8, sizeof arg) && arg) strlcpy(label, guest_string(arg), sizeof label);
            strlcpy(name, label, 64);
            g_stand_in_state[slot] = REAL;
            note_persona(desc_at);
            if (!start_service(label, pid, spawn_port(desc_at, PORT_SPECIAL, TASK_BOOTSTRAP_PORT))) {
                g_stand_in_state[slot] = RUNNING;
                ik_log("  not run: stand-in %d counts as running\n", pid);
            }
        } else {
            uint64_t arg = 0;
            bool init = strcmp(base, "usermanagerd") == 0 && copy_in(&arg, argv_at + 8, sizeof arg) && arg &&
                        strcmp(guest_string(arg), "--init") == 0;
            g_stand_in_state[slot] = REAL;
            bool started = init && start_boot_task(pid);
            // An app (SpringBoard) stays; launchd would start it again every 5 seconds.
            bool app = !started && strstr(guest_string(path_at), ".app/"), shell = false;
            if (app && g_with_shell && strstr(guest_string(path_at), "/SpringBoard.app/SpringBoard")) {
                note_persona(desc_at);
                note_environment(f->x[4]);
                g_stand_in_state[slot] = SHELL; // before it can end
                shell = start_service(SHELL_LABEL, pid, spawn_port(desc_at, PORT_SPECIAL, TASK_BOOTSTRAP_PORT));
            }
            if (!shell) g_stand_in_state[slot] = app ? APP : ENDED;
            if (shell) ik_log("  SpringBoard is the real one\n");
            else if (app) ik_log("  not run: stand-in %d counts as running\n", pid);
            else if (!started) {
                ik_log("  not run: stand-in %d reports success\n", pid);
            }
        }
        if (pid_out && !copy_out(pid_out, &pid, sizeof pid)) fail(f, EFAULT); else done(f, 0);
        return;
    }
    if (strncmp(path, "/programs/", 10) != 0 || strchr(path + 10, '/') || g_process_count == MAX_PROCS) {
        fail(f, ENOENT);
        return;
    }
    process *child = calloc(1, sizeof *child);
    if (!child) { fail(f, ENOMEM); return; }
    strlcpy(child->exec_path, GUEST_EXEC, sizeof child->exec_path);
    strlcpy(child->main_path, g_main_path, sizeof child->main_path);
    char *slash = strrchr(child->main_path, '/');
    size_t stem = slash ? (size_t)(slash + 1 - child->main_path) : 0;
    snprintf(child->main_path + stem, sizeof child->main_path - stem, "%s.macho", path + 10);
    if (access(child->main_path, R_OK) != 0) { free(child); fail(f, ENOENT); return; }

    for (; child->argc < MAX_ARGS; child->argc++) {
        uint64_t arg = 0;
        if (!copy_in(&arg, argv_at + (uint64_t)child->argc * 8, sizeof arg) || !arg) break;
        strlcpy(child->args[child->argc], guest_string(arg), sizeof child->args[0]);
    }
    // Pipes are inherited, under the same numbers.
    for (int i = 0; i < g_fd_count; i++) {
        if (strcmp(g_fd_paths[i], "pipe") != 0) continue;
        child->fds[child->fd_count] = g_fds[i];
        strlcpy(child->fd_paths[child->fd_count], "pipe", sizeof child->fd_paths[0]);
        child->fd_inherited[child->fd_count++] = true;
    }
    child->number = g_process_count + 1;
    pthread_t host;
    if (!process_load(child, g_dyld_path)) { free(child); fail(f, ENOMEM); return; }
    g_processes[g_process_count++] = child;
    int pid = 100 + child->number;
    if (pid_out && !copy_out(pid_out, &pid, sizeof pid)) { fail(f, EFAULT); return; }
    if (pthread_create(&host, NULL, child_main, child)) { fail(f, EAGAIN); return; }
    pthread_detach(host);
    done(f, 0);
}

// Puts the program in an app folder of its own. Apple's frameworks ask which app
// they run in, and some crash when there is none. Needs P and the data folder.
#define APP_FOLDER "/data/Metal.app"
static void make_app(process *p) {
    static const char info[] =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
        "<plist version=\"1.0\"><dict>\n"
        "<key>CFBundleIdentifier</key><string>cafe.prism.metal</string>\n"
        "<key>CFBundleExecutable</key><string>Metal</string>\n"
        "<key>CFBundleName</key><string>Metal</string>\n"
        "<key>CFBundlePackageType</key><string>APPL</string>\n"
        "<key>CFBundleVersion</key><string>1</string>\n"
        "</dict></plist>\n";
    mkdir(host_path(APP_FOLDER), 0700);
    int out = open(host_path(APP_FOLDER "/Info.plist"), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    bool ok = out >= 0 && write(out, info, sizeof info - 1) == (ssize_t)(sizeof info - 1);
    if (out >= 0) close(out);
    int in = open(p->main_path, O_RDONLY);
    out = open(host_path(APP_FOLDER "/Metal"), O_WRONLY | O_CREAT | O_TRUNC, 0700);
    static char part[1u << 16];
    ssize_t n = 0;
    while (in >= 0 && out >= 0 && (n = read(in, part, sizeof part)) > 0)
        if (write(out, part, (size_t)n) != n) { n = -1; break; }
    ok = ok && in >= 0 && out >= 0 && n == 0;
    if (in >= 0) close(in);
    if (out >= 0) close(out);
    if (ok) strlcpy(p->exec_path, APP_FOLDER "/Metal", sizeof p->exec_path);
    ik_log("app folder: %s\n", ok ? p->exec_path : strerror(errno));
}

bool ik_run_dyld(const char *dyld_path, const char *main_path, char *log, size_t log_size) {
    ik_begin_log(log, log_size);
    if (!ik_jit_ready()) {
        ik_log("blocked: no JIT. Enable it with StikDebug, then run again.\n");
        return false;
    }
    char build[32] = "?";
    size_t n = sizeof build;
    sysctlbyname("kern.osversion", build, &n, NULL, 0);
    ik_log("host build %s\ndyld: %s\n", build, dyld_path);
    if (!cache_open()) return false;

    ik_shared(NULL);
    static process first; // static: threads may still look at it after we return
    memset(&first, 0, sizeof first);
    first.number = 1;
    first.argc = 1;
    strlcpy(first.args[0], GUEST_EXEC, sizeof first.args[0]);
    strlcpy(first.exec_path, GUEST_EXEC, sizeof first.exec_path);
    strlcpy(first.main_path, main_path, sizeof first.main_path);
    const char *program = strrchr(main_path, '/');
    first.sees_system = program && strcmp(program, "/metal.macho") == 0;
#ifdef IK_HOST_TEST
    first.sees_system |= program && strcmp(program, "/screen.macho") == 0; // a Mac's IOSurface wants an app's folder
#endif
    strlcpy(g_dyld_path, dyld_path, sizeof g_dyld_path);
    g_processes[0] = &first;
    g_process_count = 1;
    g_calls = g_quiet = 0;
    g_service_count = 0;
    ik_clear_images();

    P = &first;
    if (!process_load(&first, dyld_path)) { cache_close(); return false; }
    ik_fault_hook = on_guest_fault;
    mkdir(host_path("/data"), 0700);
    if (first.sees_system) make_app(&first);
    process_run(&first);

    // Give children a moment to finish before their memory goes away.
    bool all = false;
    for (int tries = 0; tries < 300 && !all; tries++) {
        all = true;
        for (int i = 1; i < g_process_count; i++) all &= g_processes[i]->finished;
        if (!all) usleep(10000);
    }
    ik_log("ended with code %d after %d calls (+%d routine)\n", first.exit_code, g_calls, g_quiet);
    int code = first.exit_code;
    if (all) {
        ik_fault_hook = NULL;
        for (int i = 0; i < g_process_count; i++) {
            process *p = g_processes[i];
            P = p;
            bool threads = stop_workers(p);
            cache_report(p->copy);
            close_fds();
            // Guest allocations are left in place until the app closes.
            munmap(p->stack, STACK_BYTES);
            free(p->tsd);
            ik_unload(&p->main);
            ik_unload(&p->dyld);
            if (i && !threads) free(p); // its threads may still be on their way out
        }
        cache_close();
    }
    g_process_count = 0;
    return code == 0;
}

// A system service is expected to keep running. It gets its own thread, and we
// report what it did after `seconds`. A service that is still alive then cannot
// be torn down, so only one such run is possible per launch of the app.
// With a client, that program is started once the service has checked in, and
// its success is the result.
bool ik_run_service(const char *dyld_path, const char *main_path, const char *exec_path,
                    const char *client_path, int seconds, char *log, size_t log_size) {
    static bool used;
    if (used) { // the log of the run before is still being written, and wanted
        snprintf(log, log_size, "Close Brew and open it again before the next run.\ntrace.txt still has the last one.\n");
        return false;
    }
    ik_begin_log(log, log_size);
    if (!ik_jit_ready()) { ik_log("blocked: no JIT. Enable it with StikDebug, then run again.\n"); return false; }
    if (access(main_path, R_OK) != 0) { ik_log("not found: %s\nPut the file in Brew's folder in Files.\n", main_path); return false; }
    if (!cache_open()) return false;
    ik_shared(NULL);
    used = true;

    static process service;
    service.number = 1;
    service.argc = 1;
    strlcpy(service.args[0], exec_path, sizeof service.args[0]);
    strlcpy(service.exec_path, exec_path, sizeof service.exec_path);
    service.first_process = service.managed = strcmp(exec_path, "/sbin/launchd") == 0;
    service.sees_system = service.first_process;
    service.pid = 1;
    strlcpy(service.main_path, main_path, sizeof service.main_path);
    strlcpy(g_dyld_path, dyld_path, sizeof g_dyld_path);
    g_processes[0] = &service;
    g_process_count = 1;
    g_calls = g_quiet = g_service_count = 0;
    ik_clear_images();
    P = &service;
    if (!process_load(&service, dyld_path)) return false;
    ik_fault_hook = on_guest_fault;
    mkdir(host_path("/data"), 0700);
    if (service.first_process) {
        write_users();
        list_offered();
        mkdir(host_path("/data/programs"), 0700);
        static const char *const folders[] = { "/private", "/private/var", "/private/var/tmp", "/private/var/run",
                                               "/private/var/db", "/private/var/db/launchd.db",
                                               "/private/var/db/com.apple.xpc.launchd", "/private/var/log",
                                               "/private/var/log/com.apple.xpc.launchd", "/private/var/mobile", "/private/var/mobile/tmp",
                                               "/private/var/mobile/Library", "/private/var/mobile/Library/Preferences",
                                               "/private/var/root", "/private/var/root/Library",
                                               "/private/var/root/Library/Preferences", "/private/var/preferences",
                                               "/private/var/keybags", "/private/var/logs",
                                               "/private/var/installd", "/private/var/empty", "/private/var/db/lsd",
                                               "/private/var/mobile/Library/Caches", "/private/var/root/Library/Caches",
                                               // Where apps and services keep their data: there from the factory.
                                               "/private/var/mobile/Containers", "/private/var/mobile/Containers/Data",
                                               "/private/var/mobile/Containers/Data/Application",
                                               "/private/var/mobile/Containers/Data/InternalDaemon",
                                               "/private/var/mobile/Containers/Data/PluginKitPlugin",
                                               "/private/var/mobile/Containers/Data/TempDir",
                                               "/private/var/mobile/Containers/Data/VPNPlugin",
                                               "/private/var/mobile/Containers/Data/XPCService",
                                               "/private/var/mobile/Containers/Shared",
                                               "/private/var/mobile/Containers/Shared/AppGroup",
                                               "/private/var/mobile/Containers/Staging", "/private/var/mobile/Containers/Temp",
                                               "/private/var/containers", "/private/var/containers/Bundle",
                                               "/private/var/containers/Bundle/Application", "/private/var/containers/Data",
                                               "/private/var/containers/Data/System", "/private/var/containers/Shared",
                                               "/private/var/containers/Shared/SystemGroup", "/private/var/containers/Staging",
                                               "/private/var/containers/Temp",
                                               "/private/var/mobile/Library/MobileContainerManager",
                                               "/private/var/root/Library/MobileContainerManager",
                                               "/private/var/Managed Preferences", "/private/var/Managed Preferences/mobile" };
        for (size_t i = 0; i < sizeof folders / sizeof folders[0]; i++) {
            char folder[128];
            snprintf(folder, sizeof folder, "/data%s", folders[i]);
            mkdir(host_path(folder), 0700);
        }
    }
    const char *client_file = client_path ? strrchr(client_path, '/') : NULL;
    strlcpy(S->wanted, client_file && strcmp(client_file, "/layer.macho") == 0 ? "com.apple.backboard.display.services" : "",
            sizeof S->wanted);
    if (S->wanted[0] || g_with_shell) hide_boot_logo();
    if (g_with_shell) ready_for_home_screen();
    renew_app_list();
    pthread_t host;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_set_qos_class_np(&attr, QOS_CLASS_USER_INITIATED, 0);
    if (pthread_create(&host, &attr, child_main, &service)) return false;
    pthread_detach(host);

    // The settings test is two programs: one stores, the next one reads. The one that draws
    // starts once backboardd is ready, and the run goes on when it has ended.
    const char *client_name = client_path ? strrchr(client_path, '/') : NULL;
    const bool draws = client_name && strcmp(client_name, "/layer.macho") == 0;
    int rounds = client_name && strcmp(client_name, "/prefs.macho") == 0 ? 2 : 1;
    static process clients[2];
    process *client = &clients[0];
    bool started = false;
    if (client_path) {
        // The real launchd has a whole start-up to get through first.
        for (int i = 0; i < (service.managed ? 400 : 100) && !g_service_count && !g_checked_in && !service.finished; i++)
            usleep(100000);
        started = g_service_count || g_checked_in;
        if (!started) ik_log("the service never checked in; its client was not started\n");
    }
    for (int round = 0; started && round < rounds; round++) {
        if (round && (!client->finished || client->exit_code)) break;
        client = &clients[round];
        if (service.managed) { // one more program under launchd, though launchd did not start it
            pthread_mutex_lock(&g_syscall_lock);
            strlcpy(g_stand_in_names[g_stand_ins], "cafe.prism.client", 64);
            g_stand_in_state[g_stand_ins] = REAL;
            client->pid = STAND_IN_FIRST + g_stand_ins++;
            pthread_mutex_unlock(&g_syscall_lock);
            client->managed = client->sees_system = true;
            client->bootstrap = draws && g_user_port ? g_user_port : g_launchd_port;
            client->uid = draws ? 501 : 0;
        }
        strlcpy(client->args[client->argc++], GUEST_EXEC, sizeof client->args[0]);
        if (round) strlcpy(client->args[client->argc++], "read", sizeof client->args[0]);
        strlcpy(client->exec_path, GUEST_EXEC, sizeof client->exec_path);
        strlcpy(client->main_path, client_path, sizeof client->main_path);
        pthread_mutex_lock(&g_syscall_lock);
        client->number = g_process_count + 1;
        bool loaded = g_process_count < MAX_PROCS && process_load(client, dyld_path);
        if (loaded && client->managed) enroll(client, getpid());
        if (loaded) g_processes[g_process_count++] = client;
        pthread_mutex_unlock(&g_syscall_lock);
        if (loaded && pthread_create(&host, &attr, child_main, client) == 0) pthread_detach(host);
        else if (!draws) return false;
        else ik_log("no place for the program that draws\n");
        for (int i = 0; !draws && i < seconds * 10 && !service.finished && !client->finished; i++) usleep(100000);
    }
    pthread_attr_destroy(&attr);
    if (!client_path || draws) for (int i = 0; i < seconds * 10 && !service.finished; i++) {
        if (i && i % 100 == 0) ik_log("---- %d s of %d ----\n", i / 10, seconds); // tells a cut off run from a quiet one
        if (i && i % 100 == 0 && service.managed) log_work();
        if (g_with_shell && i && i % 100 == 0) log_progress();
        if (g_with_shell) hang_up();
        if ((draws || g_with_shell) && i && i % 50 == 0) {
            static int before;
            static uint64_t then;
            const int frames = ik_panel_frames();
            const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            if (then && frames) ik_log("display: %d pictures so far, %.1f a second\n", frames, (frames - before) / ((double)(now - then) / 1e9));
            before = frames;
            then = now;
        }
        if (i == (seconds - 10) * 10 && service.managed) log_whereabouts();
        watch_drawing();
        usleep(100000);
    }
    if (service.finished) ik_log("%s exited with code %d", exec_path, service.exit_code);
    else ik_log("%s is still running after %d s", exec_path, seconds);
    ik_log(", %d calls logged (+%d routine)\n", g_calls, g_quiet);
    if (ik_panel_show(0) >= 0) ik_log("display: the window server has shown %d pictures by itself\n", ik_panel_frames());
    if (service.managed)
        for (int i = 1; i < g_process_count; i++) {
            const process *p = g_processes[i];
            if (p->finished) ik_log("summary: %d %s%s ended with code %d\n", p->number, p->exec_path,
                                    p->boot_task ? " --init" : "", p->exit_code);
            else ik_log("summary: %d %s is running\n", p->number, p->exec_path);
        }
    for (int i = 0; service.managed && i < S->members; i++) {
        const sh_member *m = &S->member[i];
        if (m->real == getpid()) continue;
        if (m->finished) ik_log("summary: %d %s ended with code %d, in helper process %d\n", m->number, m->path, m->exit_code, m->real);
        else if (m->real) ik_log("summary: %d %s is running, in helper process %d\n", m->number, m->path, m->real);
        else ik_log("summary: %d %s never started in the helper\n", m->number, m->path);
    }
    cache_report(service.copy);
    if (client_path) {
        bool passed = client == &clients[rounds - 1] && client->finished && client->exit_code == 0;
        if (rounds == 2) { // without the service, the frameworks quietly read and write files themselves
            bool served = false;
            for (int i = 0; i < g_process_count; i++) served |= strstr(g_processes[i]->exec_path, "/cfprefsd") != NULL;
            ik_log("cfprefsd ran: %s\n", served ? "yes" : "no");
            passed = passed && served;
        }
        if (client->finished) ik_log("client exited with code %d: %s\n", client->exit_code, passed ? "PASS" : "FAIL");
        else ik_log("client did not finish: FAIL\n");
        return passed;
    }
    return !service.finished || service.exit_code == 0;
}
