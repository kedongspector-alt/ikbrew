// Position-independent test guest. It is copied out of the app and patched,
// never run in place. Exits 0 only if every syscall behaved as expected.
.text
.p2align 2
.globl _guest_start
.globl _guest_code_end
.globl _guest_end
_guest_start:
    mov  x0, #1              // write(1, msg, len)
    adr  x1, Lmsg
    adr  x2, Lmsg_end
    sub  x2, x2, x1
    mov  x16, #4
    svc  #0x80
    b.cs Lfail

    mov  x16, #20            // getpid() -> 1
    svc  #0x80
    cmp  x0, #1
    b.ne Lfail

    mov  x16, #999           // unimplemented -> carry set
    svc  #0x80
    b.cc Lfail

    mov  x0, #0              // exit(0)
    mov  x16, #1
    svc  #0x80
Lfail:
    mov  x0, #1              // exit(1)
    mov  x16, #1
    svc  #0x80
    brk  #0
_guest_code_end:
Lmsg:
    .ascii "hello from the guest\n"
Lmsg_end:
    .p2align 2
_guest_end:
