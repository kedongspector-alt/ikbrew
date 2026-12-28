// SPDX-License-Identifier: GPL-3.0-or-later
// The test guest: a freestanding static executable with no libc and no dyld.
// Exit code 0 only if every check passes; otherwise it names the failed check.
typedef unsigned long u64;

static u64 sys3(u64 num, u64 a, u64 b, u64 c, int *failed) {
    register u64 x16 __asm__("x16") = num;
    register u64 x0 __asm__("x0") = a;
    register u64 x1 __asm__("x1") = b;
    register u64 x2 __asm__("x2") = c;
    int carry;
    __asm__ volatile("svc #0x80\n\tcset %w[carry], cs"
                     : [carry] "=r"(carry), "+r"(x0), "+r"(x1)
                     : "r"(x16), "r"(x2)
                     : "memory", "cc");
    if (failed) *failed = carry;
    return x0;
}

static u64 length(const char *s) {
    u64 n = 0;
    while (s[n]) n++;
    return n;
}

static void print(const char *s) { sys3(4, 1, (u64)s, length(s), 0); }

static _Noreturn void quit(int code) {
    sys3(1, (u64)code, 0, 0, 0);
    __builtin_trap();
}

static void check(int ok, const char *what) {
    if (ok) return;
    print("check failed: ");
    print(what);
    print("\n");
    quit(1);
}

static volatile int counter = 41;  // __data
static volatile char zeroed[40000]; // __bss, spans several pages

_Noreturn void start(int argc, char **argv) {
    print("hello from a loaded Mach-O\n");

    counter++;
    check(counter == 42, "initialised data");
    for (u64 i = 0; i < sizeof zeroed; i++) check(zeroed[i] == 0, "bss is zero");
    zeroed[sizeof zeroed - 1] = 7;
    check(zeroed[sizeof zeroed - 1] == 7, "bss is writable");

    check(argc == 2, "argc");
    print("argv[1] = ");
    print(argv[1]);
    print("\n");

    check(sys3(20, 0, 0, 0, 0) == 1, "getpid");
    int failed = 0;
    sys3(999, 0, 0, 0, &failed);
    check(failed, "unknown call sets carry");

    print("all checks passed\n");
    quit(0);
}
