// Runs a real dyld as the guest and records what it asks the kernel for. Only
// enough calls are answered to keep it moving; the rest return an error and
// show up in the log as the to-do list.
#include "ikernel.h"
#include "kernel_internal.h"
#include "loader.h"

#include <errno.h>
#include <mach/mach.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <unistd.h>

#define STACK_BYTES (8u << 20)
#define MAX_CALLS   400
#define PLATFORM    0x80000000u

static ik_image g_dyld, g_main;
static int g_calls;

// Guest pointers are untrusted: copy through the VM layer so a bad one is an
// error here instead of a crash.
static bool copy_in(void *to, uint64_t from, size_t len) {
    vm_size_t got = 0;
    return vm_read_overwrite(mach_task_self(), (vm_address_t)from, len, (vm_address_t)to, &got)
               == KERN_SUCCESS && got == len;
}

static bool copy_out(uint64_t to, const void *from, size_t len) {
    return vm_write(mach_task_self(), (vm_address_t)to, (vm_offset_t)from,
                    (mach_msg_type_number_t)len) == KERN_SUCCESS;
}

static const char *guest_string(uint64_t at) {
    static char s[256];
    size_t n = 0;
    while (n < sizeof s - 1 && copy_in(&s[n], at + n, 1) && s[n]) n++;
    s[n] = 0;
    return s;
}

static const char *name_of(int64_t num) {
    static const struct { int num; const char *name; } names[] = {
        { 1, "exit" }, { 3, "read" }, { 4, "write" }, { 5, "open" }, { 6, "close" }, { 20, "getpid" },
        { 24, "getuid" }, { 25, "geteuid" }, { 33, "access" }, { 73, "munmap" }, { 74, "mprotect" },
        { 92, "fcntl" }, { 153, "pread" }, { 169, "csops" }, { 170, "csops_audittoken" },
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

static void done(ik_frame *f, uint64_t value) { f->x[0] = value; f->nzcv &= ~IK_CARRY; }
static void fail(ik_frame *f, int err)       { f->x[0] = (uint64_t)err; f->nzcv |= IK_CARRY; }

static void dyld_syscall(ik_frame *f) {
    if (++g_calls > MAX_CALLS) {
        ik_log("stopping: %d calls made\n", MAX_CALLS);
        ik_exit_guest(-2);
    }
    // The platform trap is a 32-bit value; everything else is a signed number.
    if ((uint32_t)f->x[16] == PLATFORM) {
        ik_log("platform call %llu (0x%llx)\n", (unsigned long long)f->x[3], (unsigned long long)f->x[0]);
        if (f->x[3] == 2) ik_guest_tsd = f->x[0]; // set thread pointer
        f->x[0] = 0;
        return;
    }
    int64_t num = (int32_t)f->x[16];
    if (num == 0) { // indirect syscall: number in x0, arguments shifted
        num = (int32_t)f->x[0];
        memmove(&f->x[0], &f->x[1], 8 * sizeof f->x[0]);
    }
    uint64_t a = f->x[0], b = f->x[1], c = f->x[2];
    ik_log("%lld %s(0x%llx, 0x%llx, 0x%llx)\n", (long long)num, name_of(num),
           (unsigned long long)a, (unsigned long long)b, (unsigned long long)c);

    if (num < 0) { // Mach traps return a kern_return_t or a port, no carry
        switch (num) {
        case -10: { // mach_vm_allocate(target, *addr, size, flags)
            vm_address_t at = 0;
            kern_return_t kr = vm_allocate(mach_task_self(), &at, (vm_size_t)c, VM_FLAGS_ANYWHERE);
            uint64_t out = at;
            if (kr == KERN_SUCCESS && !copy_out(b, &out, sizeof out)) kr = KERN_INVALID_ADDRESS;
            f->x[0] = (uint64_t)kr;
            return;
        }
        case -12: case -14: f->x[0] = KERN_SUCCESS; return;
        case -26: f->x[0] = 0x1103; return; // placeholder port names
        case -27: f->x[0] = 0x1203; return;
        case -28: f->x[0] = 0x1303; return;
        case -29: f->x[0] = 0x1403; return;
        default:  f->x[0] = KERN_FAILURE; return;
        }
    }

    switch (num) {
    case 1:
        ik_exit_guest((int)a);
    case 4: case 397: {
        char text[512];
        size_t n = c < sizeof text - 1 ? (size_t)c : sizeof text - 1;
        if (!copy_in(text, b, n)) { fail(f, EFAULT); return; }
        text[n] = 0;
        ik_log("  output: %s\n", text);
        done(f, c);
        return;
    }
    case 520: case 521: // (namespace, code, payload, size, reason string)
        ik_log("  guest aborted: %s\n", guest_string(f->x[4]));
        ik_exit_guest(-3);
    case 5: case 33: case 338: case 340: case 398:
        ik_log("  path: %s\n", guest_string(a));
        fail(f, ENOENT);
        return;
    case 463:
        ik_log("  path: %s\n", guest_string(b));
        fail(f, ENOENT);
        return;
    case 274:
        ik_log("  name: %s\n", guest_string(a));
        fail(f, ENOENT);
        return;
    case 20:  done(f, 1); return;
    case 24: case 25: done(f, 501); return;
    case 327: done(f, 0); return;
    case 372: done(f, 1); return;
    case 500: { // getentropy(buffer, length <= 256)
        uint8_t random[256];
        if (b > sizeof random) { fail(f, EINVAL); return; }
        arc4random_buf(random, (size_t)b);
        if (!copy_out(a, random, (size_t)b)) fail(f, EFAULT);
        else done(f, 0);
        return;
    }
    default:
        ik_log("  unimplemented\n");
        fail(f, ENOSYS);
        return;
    }
}

// The stack dyld expects from the kernel:
// mach_header, argc, argv..., 0, envp..., 0, apple..., 0.
static uint8_t *dyld_stack(uint8_t *stack) {
    char *strings = (char *)(stack + STACK_BYTES - 512);
    static const char argv0[] = "/private/var/containers/hello";
    static const char apple0[] = "executable_path=/private/var/containers/hello";
    memcpy(strings, argv0, sizeof argv0);
    memcpy(strings + 128, apple0, sizeof apple0);
    uint64_t *sp = (uint64_t *)(stack + STACK_BYTES - 512 - 8 * 8);
    sp[0] = (uint64_t)g_main.header;
    sp[1] = 1;                          // argc
    sp[2] = (uint64_t)strings;          // argv[0]
    sp[3] = 0;
    sp[4] = 0;                          // empty envp
    sp[5] = (uint64_t)(strings + 128);  // apple[0]
    sp[6] = 0;
    return (uint8_t *)sp;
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

    if (!ik_load(dyld_path, &g_dyld, true)) return false;
    if (!ik_load(main_path, &g_main, true)) { ik_unload(&g_dyld); return false; }
    ik_clear_images();
    ik_note_image("dyld", g_dyld.rx, g_dyld.size);
    ik_note_image("main", g_main.rx, g_main.size);
    ik_log("dyld at %p, main at %p\n", g_dyld.rx, g_main.header);

    uint8_t *stack = mmap(NULL, STACK_BYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    void *tsd = calloc(1, 1u << 14);
    if (stack == MAP_FAILED || !tsd) {
        ik_log("out of memory\n");
        ik_unload(&g_main);
        ik_unload(&g_dyld);
        return false;
    }
    ik_guest_tsd = (uint64_t)tsd; // until dyld installs its own
    g_calls = 0;
    int code = ik_execute(dyld_syscall, g_dyld.entry, dyld_stack(stack), 0, NULL);
    ik_log("ended with code %d after %d calls\n", code, g_calls);

    // Memory the guest allocated is left in place until the app closes.
    munmap(stack, STACK_BYTES);
    free(tsd);
    ik_unload(&g_main);
    ik_unload(&g_dyld);
    return code == 0;
}
