// Import thunks: a call from lifted x86-64 code (System V convention, registers in cpu_t) to a
// native arm64 function (AAPCS64, Apple's variant).
//
// The two conventions hand out integer and vector argument registers independently and in order,
// so for a function of up to 8 integer and 8 floating-point scalar arguments the call is a plain
// copy: rdi, rsi, rdx, rcx, r8, r9 -> x0-x5, the 7th and 8th integer arguments (x86's stack) -> x6,
// x7, xmm0-7 -> q0-q7; the result comes back from x0/x1 and q0/q1 into rax/rdx and xmm0/xmm1. What
// that copy gets wrong needs the signature: structs by value (System V splits them by eightbyte
// class, AAPCS64 uses HFAs and indirect pointers), struct results over 16 bytes (rdi vs x8),
// variadic functions (Apple passes every variadic argument on the stack) and va_list (a struct
// pointer on x86, a plain pointer here). Those are classified here and handled case by case.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "a64.h"

x_image *a64_main_image;

// Variadic functions and their fixed arguments. Their variadic part needs the format to be known
// (System V's registers don't say in what order integer and floating-point arguments came).
static const struct { const char *name; int nfixed; } variadic[] = {
    {"_printf", 1}, {"_fprintf", 2}, {"_sprintf", 2}, {"_snprintf", 3}, {"_asprintf", 2}, {"_dprintf", 2},
    {"_sscanf", 2}, {"_fscanf", 2}, {"_scanf", 1}, {"_syslog", 2}, {"_open", 2}, {"_openat", 3}, {"_fcntl", 2},
    {"_ioctl", 2}, {"_NSLog", 1}, {"_CFStringCreateWithFormat", 3}, {"_execl", 2}, {"_execlp", 2},
    {"___sprintf_chk", 4}, {"___snprintf_chk", 5}, {"___fprintf_chk", 3}, {"___printf_chk", 2},
};

void a64_classify(x_import *im) {
    if (!im->fn) { im->kind = IMP_MISSING; return; }
    for (size_t i = 0; i < sizeof variadic / sizeof *variadic; i++)
        if (!strcmp(im->name, variadic[i].name)) { im->kind = IMP_VARIADIC; im->nfixed = variadic[i].nfixed; return; }
    const char *n = im->name + 1;
    if (!strncmp(n, "v", 1) && (strstr(n, "printf") || strstr(n, "scanf"))) { im->kind = IMP_VALIST; return; }
    if (strstr(n, "printf_chk") && n[2] == 'v') { im->kind = IMP_VALIST; return; }
    im->kind = IMP_GENERIC;
}

static void unsupported(const x_import *im, const char *why) {
    fprintf(stderr, "[thunk] %s: %s (not handled yet)\n", im->name, why);
    abort();
}

static const int int_regs[6] = {RDI, RSI, RDX, RCX, R8, R9};

static void call_generic(cpu_t *c, void *fn) {
    a64_regs in, out;
    memset(&in, 0, sizeof in);
    for (int i = 0; i < 6; i++) in.x[i] = c->gpr[int_regs[i]];
    uint64_t sp = c->gpr[RSP];               // [sp] is the return address the lifted caller pushed
    in.x[6] = LD64(sp + 8);
    in.x[7] = LD64(sp + 16);
    for (int i = 0; i < 8; i++) memcpy(in.v[i], c->xmm[i], 16);
    a64_call(&in, fn, &out);
    c->gpr[RAX] = out.x[0];
    c->gpr[RDX] = out.x[1];
    memcpy(c->xmm[0], out.v[0], 16);
    memcpy(c->xmm[1], out.v[1], 16);
    c->gpr[RSP] = sp + 8;                    // the callee's ret
}

static void call_import(cpu_t *c, x_import *im) {
    im->calls++;
    if (im->kind == IMP_MISSING) unsupported(im, "no native function of that name");
    if (im->kind == IMP_VALIST) unsupported(im, "takes a va_list");
    if (im->kind == IMP_VARIADIC) unsupported(im, "variadic");
    call_generic(c, im->fn);
}

void a64_native_call(cpu_t *c, uint64_t target) {
    for (int hops = 0; hops < 4; hops++) {
        if (target - x_marker_base < 16ull * x_nimports) {
            call_import(c, &x_imports[(target - x_marker_base) / 16]);
            return;
        }
        // A stub (jmp [rip + slot]) in the image: follow its pointer, bound to an import marker
        // or to lifted code.
        const x_image *im = a64_main_image;
        if (im && target - im->base < im->size) {
            const uint8_t *p = (const uint8_t *)(uintptr_t)target;
            if (p[0] == 0xff && p[1] == 0x25) {
                int32_t rel;
                memcpy(&rel, p + 2, 4);
                target = LD64(target + 6 + (int64_t)rel);
                lifted_fn f = rt_lookup(target);
                if (f) { f(c); return; }
                continue;
            }
        }
        break;
    }
    // A native function reached through a pointer (dlsym, a callback table of our own code):
    // called as a C function with the generic register mapping.
    if (x_is_native_code((const void *)(uintptr_t)target)) {
        call_generic(c, (void *)(uintptr_t)target);
        return;
    }
    const x_image *im = a64_main_image;
    if (im && target - im->base < im->size)
        fprintf(stderr, "[thunk] call to image+%#llx: not lifted\n", (unsigned long long)(target - im->base));
    else
        fprintf(stderr, "[thunk] call to %#llx: neither lifted code nor an import\n", (unsigned long long)target);
    abort();
}
