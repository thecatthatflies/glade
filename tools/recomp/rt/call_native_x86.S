// void call_native(cpu_t *c, uint64_t fn): run original x86-64 code with the register state in c.
// Not reentrant: original code must not call back into lifted code (true for the in-process
// differential tests; the real switchover replaces this).
    .intel_syntax noprefix
    .text
    .globl _call_native
_call_native:
    push rbp
    push rbx
    push r12
    push r13
    push r14
    push r15
    mov [rip + cn_host_rsp], rsp
    mov [rip + cn_c], rdi
    mov [rip + cn_fn], rsi
    .irp i, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15
    movdqu xmm\i, [rdi + 128 + 16 * \i]
    .endr
    mov rax, [rdi + 0]
    mov rcx, [rdi + 8]
    mov rdx, [rdi + 16]
    mov rbx, [rdi + 24]
    mov rbp, [rdi + 40]
    mov rsi, [rdi + 48]
    mov r8, [rdi + 64]
    mov r9, [rdi + 72]
    mov r10, [rdi + 80]
    mov r11, [rdi + 88]
    mov r12, [rdi + 96]
    mov r13, [rdi + 104]
    mov r14, [rdi + 112]
    mov r15, [rdi + 120]
    mov rsp, [rdi + 32]
    mov rdi, [rdi + 56]
    call [rip + cn_fn]
    mov [rip + cn_tmp], rdi
    mov rdi, [rip + cn_c]
    mov [rdi + 0], rax
    mov [rdi + 8], rcx
    mov [rdi + 16], rdx
    mov [rdi + 24], rbx
    mov [rdi + 32], rsp
    mov [rdi + 40], rbp
    mov [rdi + 48], rsi
    mov rax, [rip + cn_tmp]
    mov [rdi + 56], rax
    mov [rdi + 64], r8
    mov [rdi + 72], r9
    mov [rdi + 80], r10
    mov [rdi + 88], r11
    mov [rdi + 96], r12
    mov [rdi + 104], r13
    mov [rdi + 112], r14
    mov [rdi + 120], r15
    .irp i, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15
    movdqu [rdi + 128 + 16 * \i], xmm\i
    .endr
    mov rsp, [rip + cn_host_rsp]
    pop r15
    pop r14
    pop r13
    pop r12
    pop rbx
    pop rbp
    ret

    .zerofill __DATA,__bss,cn_host_rsp,8,3
    .zerofill __DATA,__bss,cn_c,8,3
    .zerofill __DATA,__bss,cn_fn,8,3
    .zerofill __DATA,__bss,cn_tmp,8,3
