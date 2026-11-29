// Reverse trampolines: native arm64 code calling lifted x86 code (callbacks, Objective-C method
// IMPs). A fixed bank of entry points, no JIT: entry i puts i in x16 and jumps to the common
// handler, which saves the argument registers into an a64_regs block, calls
// a64_reverse(i, regs) (reverse.c) and returns x0, x1, q0-q3 from it.
#define NTRAMP 8192
    .text
    .p2align 2
    .globl _a64_tramps
_a64_tramps:
    .set i, 0
    .rept NTRAMP
    mov x16, #i
    b a64_tramp_common
    .set i, i + 1
    .endr

a64_tramp_common:
    stp x29, x30, [sp, #-16]!
    mov x29, sp
    sub sp, sp, #480                    // a64_regs (464 bytes) + alignment
    stp x0, x1, [sp, #0]
    stp x2, x3, [sp, #16]
    stp x4, x5, [sp, #32]
    stp x6, x7, [sp, #48]
    str x8, [sp, #64]
    stp q0, q1, [sp, #80]
    stp q2, q3, [sp, #112]
    stp q4, q5, [sp, #144]
    stp q6, q7, [sp, #176]
    add x9, x29, #16                    // the caller's stack arguments
    str x9, [sp, #208]                  // (nstack slot holds their address here)
    mov x0, x16
    mov x1, sp
    bl _a64_reverse
    ldp x0, x1, [sp, #0]
    ldp q0, q1, [sp, #80]
    ldp q2, q3, [sp, #112]
    mov sp, x29
    ldp x29, x30, [sp], #16
    ret
