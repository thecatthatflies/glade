// Crossing between lifted code and original x86-64 code, in both directions (see recomp.h).
//
// Lifted C runs on a per-thread side stack: the x86 stack it emulates is the thread's real one.
// The thread's state (rt_thread: side stack pointer, a scratch slot) is reached through macOS's
// per-thread slots, gs:[key*8], using only r11, which the Windows x64 convention leaves free at
// a call and after it. Reentrant: original code called from lifted code may call lifted code
// again; each crossing saves the side stack pointer and restores it on the way back.
    .intel_syntax noprefix
    .text

#define CPU_SIZE 384        // sizeof(cpu_t): 16 gprs, 16 xmm registers
#define ST_SIDE_SP 0
#define ST_FN 8
#define ST_NATIVE_SLOT 16
#define ST_NSHADOW 24
#define ST_SCRATCH 32
#define ST_SHADOW 40                    // rt_shadow records, 32 bytes: slot, ra, side_sp, host
#define SH_SLOT 0
#define SH_HOST 24

.macro THREAD_STATE reg
    mov \reg, [rip + _rt_tls_off]
    mov \reg, gs:[\reg]
.endm

// void call_native(cpu_t *c, uint64_t fn): run original code with exactly the registers in c
// (c->gpr[RSP] is the stack pointer before the call) and store the registers it returns with.
    .globl _call_native
_call_native:
    push rbp
    push rbx
    push r12
    push r13
    push r14
    push r15
    push rdi                            // c
    THREAD_STATE r11
    push qword ptr [r11 + ST_SIDE_SP]   // the side stack pointer to restore
    mov [r11 + ST_SIDE_SP], rsp         // lifted code entered from here on builds below this
    mov [r11 + ST_FN], rsi
    mov rax, [r11 + ST_NSHADOW]         // rt_call's record for this call is the top one: note
    test rax, rax                       // where this frame is, for the way back
    jz 1f
    shl rax, 5
    mov [r11 + rax + ST_SHADOW - 32 + SH_HOST], rsp
1:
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
    mov r12, [rdi + 96]
    mov r13, [rdi + 104]
    mov r14, [rdi + 112]
    mov r15, [rdi + 120]
    mov rsp, [rdi + 32]
    // The callee gets every register as the lifted code had it, r10 and r11 included (MSVC
    // relies on some of its functions leaving them alone), so the target can't sit in one:
    // park it just below the stack, where the call reads it before pushing its return address.
    mov r10, [r11 + ST_FN]
    mov [rsp - 16], r10
    mov r10, [rdi + 80]
    mov r11, [rdi + 88]
    mov rdi, [rdi + 56]
    call [rsp - 16]
    .globl _call_native_ret
_call_native_ret:                       // the unwinder maps this back (rt_return_fixup)
    // Find our frame through our record, by the return address slot (rsp - 8 now), not through
    // the side stack pointer: if an exception unwound out of lifted code that original code
    // called from inside this call, and original code caught it, that pointer still describes
    // the dead inner frames. Records above ours are dead too. Only r10, r11 (volatile) and,
    // saved for the moment, rax are used.
    // r10 and r11 are scratch in the Windows convention, but MSVC's whole-program optimisation
    // knows which of its own functions leave them alone and relies on it, so they come back as
    // the callee left them. They are about to be used here: park them first in the two dead
    // slots just below rsp (the return address the callee popped, and the one under it).
    mov [rsp - 8], r11
    mov [rsp - 16], r10
    THREAD_STATE r11
    mov [r11 + ST_SCRATCH], rax
    mov rax, [r11 + ST_NSHADOW]
    shl rax, 5
2:  sub rax, 32
    jb 3f                               // no record (a direct call_native): old behaviour
    mov r10, [r11 + rax + ST_SHADOW + SH_SLOT]
    add r10, 8
    cmp r10, rsp
    jne 2b
    mov r10, rax
    shr r10, 5
    inc r10
    mov [r11 + ST_NSHADOW], r10         // drop the dead records above ours
    mov r10, [r11 + rax + ST_SHADOW + SH_HOST]
    mov [r11 + ST_SIDE_SP], r10
    jmp 4f
3:  mov r10, [r11 + ST_SIDE_SP]
4:  mov rax, [r11 + ST_SCRATCH]
    mov r11, [r10 + 8]                  // our frame: [0] saved side sp, [8] c
    mov [r11 + 0], rax
    mov [r11 + 8], rcx
    mov [r11 + 16], rdx
    mov [r11 + 24], rbx
    mov [r11 + 32], rsp
    mov [r11 + 40], rbp
    mov [r11 + 48], rsi
    mov [r11 + 56], rdi
    mov [r11 + 64], r8
    mov [r11 + 72], r9
    mov r10, [rsp - 16]                 // the callee's r10 and r11, parked above
    mov [r11 + 80], r10
    mov r10, [rsp - 8]
    mov [r11 + 88], r10
    mov [r11 + 96], r12
    mov [r11 + 104], r13
    mov [r11 + 112], r14
    mov [r11 + 120], r15
    .irp i, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15
    movdqu [r11 + 128 + 16 * \i], xmm\i
    .endr
    THREAD_STATE r11
    mov rsp, [r11 + ST_SIDE_SP]
    pop rax
    mov [r11 + ST_SIDE_SP], rax
    pop rdi
    pop r15
    pop r14
    pop r13
    pop r12
    pop rbx
    pop rbp
    ret

// rt_entry: where a patched original function lands. rt_patch writes `jmp [rip]` to a small
// trampoline over its first 14 bytes, and the trampoline pushes the lifted function and jumps
// here: [rsp] is the lifted function, [rsp + 8] the caller's return address. No register is
// changed on the way in (r10 and r11 carry values between MSVC's own functions too).
    .globl _rt_entry
_rt_entry:
    mov [rsp - 8], r11                  // park the caller's r11 and r10 below the stack
    mov [rsp - 16], r10
    mov r10, [rsp]                      // the lifted function
    lea rsp, [rsp + 8]                  // the stack as the caller left it; parked: r11 at
                                        // [rsp - 16], r10 at [rsp - 24]
    THREAD_STATE r11
    test r11, r11
    jz 2f
    cmp rsp, [r11 + ST_NATIVE_SLOT]     // above the innermost call into original code: an
    ja 2f                               // exception unwound past it. Equal is a tail jump
                                        // from that original code: still inside the call.
1:  lock inc qword ptr [rip + _rt_entries]
    mov [r11 + ST_FN], r10
    mov r10, [r11 + ST_SIDE_SP]
    sub r10, CPU_SIZE                   // the register state, on the side stack
    and r10, -16
    mov [r10 + 0], rax
    mov [r10 + 8], rcx
    mov [r10 + 16], rdx
    mov [r10 + 24], rbx
    mov [r10 + 32], rsp
    mov [r10 + 40], rbp
    mov [r10 + 48], rsi
    mov [r10 + 56], rdi
    mov [r10 + 64], r8
    mov [r10 + 72], r9
    mov rax, [rsp - 24]                 // rax is saved already: fetch the parked r10, r11
    mov [r10 + 80], rax
    mov rax, [rsp - 16]
    mov [r10 + 88], rax
    mov [r10 + 96], r12
    mov [r10 + 104], r13
    mov [r10 + 112], r14
    mov [r10 + 120], r15
    .irp i, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15
    movdqu [r10 + 128 + 16 * \i], xmm\i
    .endr
    mov rsp, r10
    push r11
    push r10                            // c; rsp stays 16-byte aligned
    mov rdi, r10
    call [r11 + ST_FN]
    pop r11                             // c
    .irp i, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15
    movdqu xmm\i, [r11 + 128 + 16 * \i]
    .endr
    mov rax, [r11 + 0]
    mov rcx, [r11 + 8]
    mov rdx, [r11 + 16]
    mov rbx, [r11 + 24]
    mov rbp, [r11 + 40]
    mov rsi, [r11 + 48]
    mov rdi, [r11 + 56]
    mov r8, [r11 + 64]
    mov r9, [r11 + 72]
    mov r10, [r11 + 80]
    mov r12, [r11 + 96]
    mov r13, [r11 + 104]
    mov r14, [r11 + 112]
    mov r15, [r11 + 120]
    mov rsp, [r11 + 32]                 // the lifted ret popped the return address;
    lea rsp, [rsp - 8]                  // it is still in its slot
    mov r11, [r11 + 88]                 // last: r11 as the lifted code left it
    ret

2:  // First lifted call on this thread, or cleanup after an exception (rt_thread_enter). Windows
    // code has no red zone, so the stack below rsp is ours; step over the parked r10/r11, then
    // 32 + 8 pushes + 104 keep the SysV call 16-byte aligned.
    sub rsp, 32
    push rax
    push rcx
    push rdx
    push rsi
    push rdi
    push r8
    push r9
    push r10
    sub rsp, 104
    .irp i, 0,1,2,3,4,5
    movdqu [rsp + 16 * \i], xmm\i
    .endr
    lea rdi, [rsp + 200]                // rsp at entry
    call _rt_thread_enter
    .irp i, 0,1,2,3,4,5
    movdqu xmm\i, [rsp + 16 * \i]
    .endr
    add rsp, 104
    pop r10
    pop r9
    pop r8
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop rax
    add rsp, 32
    THREAD_STATE r11
    jmp 1b

    .zerofill __DATA,__bss,_rt_entries,8,3
    .globl _rt_entries
