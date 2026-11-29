// void a64_call(const a64_regs *in, void *fn, a64_regs *out): a native arm64 call with x0-x8,
// q0-q7 and stack arguments from *in; x0, x1 and q0-q3 come back in *out (layout: a64.h).
    .text
    .p2align 2
    .globl _a64_call
_a64_call:
    stp x29, x30, [sp, #-32]!
    mov x29, sp
    stp x19, x20, [sp, #16]
    mov x19, x0
    mov x20, x2
    mov x16, x1
    ldr x9, [x19, #208]                 // stack arguments
    lsl x10, x9, #3
    add x10, x10, #15
    and x10, x10, #~15
    sub sp, sp, x10
    add x11, x19, #216
    mov x12, sp
1:  cbz x9, 2f
    ldr x13, [x11], #8
    str x13, [x12], #8
    sub x9, x9, #1
    b 1b
2:  ldp q0, q1, [x19, #80]
    ldp q2, q3, [x19, #112]
    ldp q4, q5, [x19, #144]
    ldp q6, q7, [x19, #176]
    ldp x0, x1, [x19, #0]
    ldp x2, x3, [x19, #16]
    ldp x4, x5, [x19, #32]
    ldp x6, x7, [x19, #48]
    ldr x8, [x19, #64]
    blr x16
    stp x0, x1, [x20, #0]
    stp q0, q1, [x20, #80]
    stp q2, q3, [x20, #112]
    mov sp, x29
    ldp x19, x20, [sp, #16]
    ldp x29, x30, [sp], #32
    ret
