// Register-level pieces of Windows x64 structured exception handling (see seh.c).
// CONTEXT offsets: ContextFlags 0x30, MxCsr 0x34, SegCs 0x38, SegSs 0x42, EFlags 0x44,
// Rax 0x78 Rcx 0x80 Rdx 0x88 Rbx 0x90 Rsp 0x98 Rbp 0xA0 Rsi 0xA8 Rdi 0xB0 R8..R15 0xB8..0xF0,
// Rip 0xF8, FltSave 0x100 (MxCsr at +0x18), Xmm0..15 at 0x1A0 + 16*i. Size 0x4D0.

// Store every register except rsp/rip into the CONTEXT at OFF(BASE). Clobbers rax.
.macro SAVE_REGS off, base
    movq %rax, \off+0x78(\base)
    movq %rcx, \off+0x80(\base)
    movq %rdx, \off+0x88(\base)
    movq %rbx, \off+0x90(\base)
    movq %rbp, \off+0xA0(\base)
    movq %rsi, \off+0xA8(\base)
    movq %rdi, \off+0xB0(\base)
    movq %r8,  \off+0xB8(\base)
    movq %r9,  \off+0xC0(\base)
    movq %r10, \off+0xC8(\base)
    movq %r11, \off+0xD0(\base)
    movq %r12, \off+0xD8(\base)
    movq %r13, \off+0xE0(\base)
    movq %r14, \off+0xE8(\base)
    movq %r15, \off+0xF0(\base)
    movdqu %xmm0,  \off+0x1A0(\base)
    movdqu %xmm1,  \off+0x1B0(\base)
    movdqu %xmm2,  \off+0x1C0(\base)
    movdqu %xmm3,  \off+0x1D0(\base)
    movdqu %xmm4,  \off+0x1E0(\base)
    movdqu %xmm5,  \off+0x1F0(\base)
    movdqu %xmm6,  \off+0x200(\base)
    movdqu %xmm7,  \off+0x210(\base)
    movdqu %xmm8,  \off+0x220(\base)
    movdqu %xmm9,  \off+0x230(\base)
    movdqu %xmm10, \off+0x240(\base)
    movdqu %xmm11, \off+0x250(\base)
    movdqu %xmm12, \off+0x260(\base)
    movdqu %xmm13, \off+0x270(\base)
    movdqu %xmm14, \off+0x280(\base)
    movdqu %xmm15, \off+0x290(\base)
    stmxcsr \off+0x34(\base)
    stmxcsr \off+0x118(\base)
    fnstcw \off+0x100(\base)
    pushfq
    popq %rax
    movl %eax, \off+0x44(\base)
    movl $0x10001F, \off+0x30(\base)
    movw $0x33, \off+0x38(\base)
    movw $0x2B, \off+0x42(\base)
    movq \off+0x78(\base), %rax
.endm

// For the shim entry points below: the frame is FRAME bytes, CONTEXT at 0x10(%rsp). Records the
// caller's rsp (after our return) and rip (our return address).
.macro CAPTURE_CALLER frame
    subq $\frame, %rsp
    SAVE_REGS 0x10, %rsp
    leaq \frame+8(%rsp), %rax
    movq %rax, 0x10+0x98(%rsp)
    movq \frame(%rsp), %rax
    movq %rax, 0x10+0xF8(%rsp)
    movq 0x10+0x78(%rsp), %rax
.endm

// Restore what an ms_abi caller expects preserved that SysV code may clobber (rsi, rdi, xmm6-15).
.macro RESTORE_MS_NONVOL
    movq 0x10+0xA8(%rsp), %rsi
    movq 0x10+0xB0(%rsp), %rdi
    movdqu 0x10+0x200(%rsp), %xmm6
    movdqu 0x10+0x210(%rsp), %xmm7
    movdqu 0x10+0x220(%rsp), %xmm8
    movdqu 0x10+0x230(%rsp), %xmm9
    movdqu 0x10+0x240(%rsp), %xmm10
    movdqu 0x10+0x250(%rsp), %xmm11
    movdqu 0x10+0x260(%rsp), %xmm12
    movdqu 0x10+0x270(%rsp), %xmm13
    movdqu 0x10+0x280(%rsp), %xmm14
    movdqu 0x10+0x290(%rsp), %xmm15
.endm

#define FRAME 0x4E8

    .text

// WINAPI void RtlCaptureContext(CONTEXT *ctx)
    .globl _s_RtlCaptureContext
    .p2align 4
_s_RtlCaptureContext:
    SAVE_REGS 0, %rcx
    leaq 8(%rsp), %rax
    movq %rax, 0x98(%rcx)
    movq (%rsp), %rax
    movq %rax, 0xF8(%rcx)
    movq 0x78(%rcx), %rax
    ret

// WINAPI void RaiseException(DWORD code, DWORD flags, DWORD n, const ULONG_PTR *args)
//   -> seh_raise(CONTEXT *caller, code, flags, n, args) [SysV]; returns only to continue.
    .globl _s_RaiseException
    .p2align 4
_s_RaiseException:
    CAPTURE_CALLER FRAME
    movq %rcx, %rsi
    movq %r8, %rcx
    movq %r9, %r8
    leaq 0x10(%rsp), %rdi
    call _seh_raise
    RESTORE_MS_NONVOL
    addq $FRAME, %rsp
    ret

// WINAPI void RtlUnwindEx(void *frame, void *ip, EXCEPTION_RECORD *rec, void *retval,
//                         CONTEXT *ctx, UNWIND_HISTORY_TABLE *table)
//   -> seh_unwind(CONTEXT *caller, frame, ip, rec, retval, ctx) [SysV]; does not return.
    .globl _s_RtlUnwindEx
    .p2align 4
_s_RtlUnwindEx:
    CAPTURE_CALLER FRAME
    movq %rcx, %rsi
    movq %r8, %rcx
    movq %r9, %r8
    movq FRAME+0x28(%rsp), %r9
    leaq 0x10(%rsp), %rdi
    call _seh_unwind
    ud2

// WINAPI void RtlUnwind(void *frame, void *ip, EXCEPTION_RECORD *rec, void *retval)
    .globl _s_RtlUnwind
    .p2align 4
_s_RtlUnwind:
    CAPTURE_CALLER FRAME
    movq %rcx, %rsi
    movq %r8, %rcx
    movq %r9, %r8
    xorl %r9d, %r9d
    leaq 0x10(%rsp), %rdi
    call _seh_unwind
    ud2

// void seh_restore_context(const CONTEXT *ctx) [SysV]: load every register and jump to ctx->Rip
// with rsp = ctx->Rsp.
    .globl _seh_restore_context
    .p2align 4
_seh_restore_context:
    movdqu 0x1A0(%rdi), %xmm0
    movdqu 0x1B0(%rdi), %xmm1
    movdqu 0x1C0(%rdi), %xmm2
    movdqu 0x1D0(%rdi), %xmm3
    movdqu 0x1E0(%rdi), %xmm4
    movdqu 0x1F0(%rdi), %xmm5
    movdqu 0x200(%rdi), %xmm6
    movdqu 0x210(%rdi), %xmm7
    movdqu 0x220(%rdi), %xmm8
    movdqu 0x230(%rdi), %xmm9
    movdqu 0x240(%rdi), %xmm10
    movdqu 0x250(%rdi), %xmm11
    movdqu 0x260(%rdi), %xmm12
    movdqu 0x270(%rdi), %xmm13
    movdqu 0x280(%rdi), %xmm14
    movdqu 0x290(%rdi), %xmm15
    ldmxcsr 0x34(%rdi)
    movq 0x88(%rdi), %rdx
    movq 0x90(%rdi), %rbx
    movq 0xA0(%rdi), %rbp
    movq 0xA8(%rdi), %rsi
    movq 0xB8(%rdi), %r8
    movq 0xC0(%rdi), %r9
    movq 0xC8(%rdi), %r10
    movq 0xD0(%rdi), %r11
    movq 0xD8(%rdi), %r12
    movq 0xE0(%rdi), %r13
    movq 0xE8(%rdi), %r14
    movq 0xF0(%rdi), %r15
    movq 0x98(%rdi), %rax          // target rsp
    subq $8, %rax
    movq 0xF8(%rdi), %rcx          // target rip, pushed on the target stack
    movq %rcx, (%rax)
    movq %rax, %rsp
    movq 0x78(%rdi), %rax
    movq 0x80(%rdi), %rcx
    movq 0xB0(%rdi), %rdi
    ret

// void *seh_call_consolidate(CONTEXT *target, void *(WINAPI *cb)(EXCEPTION_RECORD *), EXCEPTION_RECORD *rec)
// Runs an STATUS_UNWIND_CONSOLIDATE callback (MSVC's __CxxCallCatchBlock) on the current stack.
// The unwinder treats a return address of seh_consolidate_ret as "this frame unwinds to *target"
// (the CONTEXT pointer is at 0x28 above the stack pointer after the call returns), so exceptions
// thrown inside a catch block unwind into the frame that owns the try.
    .globl _seh_call_consolidate, _seh_consolidate_ret
    .p2align 4
_seh_call_consolidate:
    pushq %rbp
    movq %rsp, %rbp
    pushq %rdi
    subq $0x28, %rsp
    movq %rdx, %rcx
    call *%rsi
_seh_consolidate_ret:
    movq %rbp, %rsp
    popq %rbp
    ret

// int seh_call_handler(handler, EXCEPTION_RECORD *rec, uint64_t frame, CONTEXT *ctx, DISPATCHER_CONTEXT *d,
//                      CONTEXT *resume) [SysV]: calls an ms_abi language handler. Like
// seh_call_consolidate, the unwinder treats seh_handler_ret as "unwinds to *resume" (the code
// that raised the exception / called RtlUnwindEx), so an unwind started inside the handler can
// walk out through the frames being dispatched, as Windows' dispatcher frames allow.
    .globl _seh_call_handler, _seh_handler_ret
    .p2align 4
_seh_call_handler:
    pushq %rbp
    movq %rsp, %rbp
    pushq %r9
    subq $0x28, %rsp
    movq %rdi, %rax
    movq %r8, %r9
    movq %rcx, %r8
    movq %rsi, %rcx
    call *%rax
_seh_handler_ret:
    movq %rbp, %rsp
    popq %rbp
    ret
