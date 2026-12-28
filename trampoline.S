// SPDX-License-Identifier: GPL-3.0-or-later
// Saves the guest's caller-saved state (a syscall must preserve it), calls
// ik_dispatch(frame), restores. Frame: x0-x17, lr, nzcv, q0-q31 = 672 bytes.
.text
.p2align 2
.globl _ik_trampoline
_ik_trampoline:
    sub  sp, sp, #672
    stp  x0,  x1,  [sp, #0]
    stp  x2,  x3,  [sp, #16]
    stp  x4,  x5,  [sp, #32]
    stp  x6,  x7,  [sp, #48]
    stp  x8,  x9,  [sp, #64]
    stp  x10, x11, [sp, #80]
    stp  x12, x13, [sp, #96]
    stp  x14, x15, [sp, #112]
    stp  x16, x17, [sp, #128]
    str  x30,      [sp, #144]
    mrs  x9, nzcv
    str  x9,       [sp, #152]
    stp  q0,  q1,  [sp, #160]
    stp  q2,  q3,  [sp, #192]
    stp  q4,  q5,  [sp, #224]
    stp  q6,  q7,  [sp, #256]
    stp  q8,  q9,  [sp, #288]
    stp  q10, q11, [sp, #320]
    stp  q12, q13, [sp, #352]
    stp  q14, q15, [sp, #384]
    stp  q16, q17, [sp, #416]
    stp  q18, q19, [sp, #448]
    stp  q20, q21, [sp, #480]
    stp  q22, q23, [sp, #512]
    stp  q24, q25, [sp, #544]
    stp  q26, q27, [sp, #576]
    stp  q28, q29, [sp, #608]
    stp  q30, q31, [sp, #640]

    mov  x0, sp
    bl   _ik_dispatch

    ldp  q0,  q1,  [sp, #160]
    ldp  q2,  q3,  [sp, #192]
    ldp  q4,  q5,  [sp, #224]
    ldp  q6,  q7,  [sp, #256]
    ldp  q8,  q9,  [sp, #288]
    ldp  q10, q11, [sp, #320]
    ldp  q12, q13, [sp, #352]
    ldp  q14, q15, [sp, #384]
    ldp  q16, q17, [sp, #416]
    ldp  q18, q19, [sp, #448]
    ldp  q20, q21, [sp, #480]
    ldp  q22, q23, [sp, #512]
    ldp  q24, q25, [sp, #544]
    ldp  q26, q27, [sp, #576]
    ldp  q28, q29, [sp, #608]
    ldp  q30, q31, [sp, #640]
    ldr  x9,       [sp, #152]
    msr  nzcv, x9
    ldr  x30,      [sp, #144]
    ldp  x0,  x1,  [sp, #0]
    ldp  x2,  x3,  [sp, #16]
    ldp  x4,  x5,  [sp, #32]
    ldp  x6,  x7,  [sp, #48]
    ldp  x8,  x9,  [sp, #64]
    ldp  x10, x11, [sp, #80]
    ldp  x12, x13, [sp, #96]
    ldp  x14, x15, [sp, #112]
    ldp  x16, x17, [sp, #128]
    add  sp, sp, #672
    ret

// ik_enter(entry, sp, regs[6]): switch to the guest's stack and jump with
// x0-x5 from `regs`. The guest never returns; it leaves through a syscall.
.globl _ik_enter
_ik_enter:
    mov  x9, x0
    mov  sp, x1
    ldp  x0, x1, [x2, #0]
    ldp  x4, x5, [x2, #32]
    ldp  x2, x3, [x2, #16]
    mov  x29, #0
    mov  x30, #0
    br   x9

// ik_raw_trap(args[9], number): a real Mach trap made by the host, used for the
// port calls the guest is allowed to make. Host code is never patched.
.globl _ik_raw_trap
_ik_raw_trap:
    mov  x16, x1
    mov  x9, x0
    ldp  x0, x1, [x9, #0]
    ldp  x2, x3, [x9, #16]
    ldp  x4, x5, [x9, #32]
    ldp  x6, x7, [x9, #48]
    ldr  x8,     [x9, #64]
    svc  #0x80
    ret
