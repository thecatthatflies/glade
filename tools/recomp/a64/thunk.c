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
#include <dlfcn.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <malloc/malloc.h>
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

// Arguments that hand lifted code to native code, found by value rather than by signature: a
// register holding the start of a lifted function is a function pointer (an integer equal to one
// by chance is vanishingly unlikely), and one pointing at a block (by its isa) has its invoke and
// copy/dispose helpers pointing into the image. Both become native trampolines (reverse.c); a
// block is patched in place, as its layout is the same on both architectures.
static void *block_isa[3];
static int in_image_code(uint64_t v) {
    const x_image *im = a64_main_image;
    return im && v >= im->text_lo && v < im->text_hi;
}
static uint64_t wrap_code(uint64_t v, const char *what) {
    if (in_image_code(v) && rt_lookup(v)) return (uint64_t)(uintptr_t)a64_native_entry(v, what);
    return v;
}
static int readable_block(uint64_t v) {
    const x_image *im = a64_main_image;
    if (!v || (v & 7)) return 0;
    uint64_t gsp = a64_guest_sp();           // the image, the guest stack in use, or the heap
    if (im && v - im->base < im->size) return 1;
    if (gsp && v >= gsp && v < gsp + (8u << 20)) return 1;
    return malloc_size((const void *)(uintptr_t)v) >= 32;
}
static void wrap_block(uint64_t v) {
    if (!block_isa[0]) {
        block_isa[0] = dlsym(RTLD_DEFAULT, "_NSConcreteStackBlock");
        block_isa[1] = dlsym(RTLD_DEFAULT, "_NSConcreteGlobalBlock");
        block_isa[2] = dlsym(RTLD_DEFAULT, "_NSConcreteMallocBlock");
    }
    if (!readable_block(v)) return;
    uint64_t *b = (uint64_t *)(uintptr_t)v;
    void *isa = (void *)(uintptr_t)b[0];
    if (isa != block_isa[0] && isa != block_isa[1] && isa != block_isa[2]) return;
    b[2] = wrap_code(b[2], "block invoke");
    uint32_t flags = (uint32_t)b[1];
    uint64_t *desc = (uint64_t *)(uintptr_t)b[3];
    if ((flags & (1u << 25)) && desc && readable_block((uint64_t)(uintptr_t)desc)) {   // copy/dispose helpers
        desc[2] = wrap_code(desc[2], "block copy");
        desc[3] = wrap_code(desc[3], "block dispose");
    }
}
static void wrap_args(a64_regs *in) {
    for (int k = 0; k < 8; k++) {
        in->x[k] = wrap_code(in->x[k], "callback");
        wrap_block(in->x[k]);
    }
}

static void call_generic(cpu_t *c, void *fn) {
    a64_regs in, out;
    memset(&in, 0, sizeof in);
    for (int i = 0; i < 6; i++) in.x[i] = c->gpr[int_regs[i]];
    uint64_t sp = c->gpr[RSP];               // [sp] is the return address the lifted caller pushed
    in.x[6] = LD64(sp + 8);
    in.x[7] = LD64(sp + 16);
    for (int i = 0; i < 8; i++) memcpy(in.v[i], c->xmm[i], 16);
    wrap_args(&in);
    uint64_t prev = a64_guest_sp();          // callbacks from fn continue below this frame
    a64_set_guest_sp(sp);
    a64_call(&in, fn, &out);
    a64_set_guest_sp(prev);
    c->gpr[RAX] = out.x[0];
    c->gpr[RDX] = out.x[1];
    memcpy(c->xmm[0], out.v[0], 16);
    memcpy(c->xmm[1], out.v[1], 16);
    c->gpr[RSP] = sp + 8;                    // the callee's ret
}

// objc_msgSend and friends: the method's type encoding, from the runtime, says how to pass the
// arguments. x86's _stret variants (result through a hidden pointer, receiver in rsi) and the old
// message-reference calls (_fixup: rsi points at {imp, sel}) both become arm64's objc_msgSend or
// objc_msgSendSuper2, which return large results through x8 themselves.
static int call_objc(cpu_t *c, x_import *im) {
    const char *n = im->name;
    if (strncmp(n, "_objc_msgSend", 13)) return 0;
    int stret = strstr(n, "stret") != NULL, super = strstr(n, "Super") != NULL, fixup = strstr(n, "fixup") != NULL;
    int recv = stret ? RSI : RDI, selr = stret ? RDX : RSI;
    if (fixup) c->gpr[selr] = LD64(c->gpr[selr] + 8);   // {imp, sel}: its selector (registered at load)
    SEL sel = (SEL)(uintptr_t)c->gpr[selr];
    Class cls = Nil;
    if (super) {                             // struct objc_super { receiver; class (current, for Super2) }
        uint64_t sup = c->gpr[recv];
        cls = (Class)(uintptr_t)LD64(sup + 8);
        if (strstr(n, "Super2")) cls = class_getSuperclass(cls);
    } else if (c->gpr[recv]) {
        cls = object_getClass((id)(uintptr_t)c->gpr[recv]);
    }
    Method m = cls ? class_getInstanceMethod(cls, sel) : NULL;
    const char *types = m ? method_getTypeEncoding(m) : NULL;
    void *fn = super ? (strstr(n, "Super2") ? dlsym(RTLD_DEFAULT, "objc_msgSendSuper2") : (void *)objc_msgSendSuper) : (void *)objc_msgSend;
    if (types && !a64_call_typed(c, fn, types)) return 1;
    if (stret) {
        fprintf(stderr, "[thunk] %s %s: no type encoding for a struct result\n", n, sel_getName(sel));
        abort();
    }
    call_generic(c, fn);                     // unknown method (forwarding): plain registers
    return 1;
}

static void call_import(cpu_t *c, x_import *im) {
    im->calls++;
    if (call_objc(c, im)) return;
    if (im->kind == IMP_MISSING) unsupported(im, "no native function of that name");
    if (im->kind == IMP_VALIST) unsupported(im, "takes a va_list");
    if (im->kind == IMP_VARIADIC) unsupported(im, "variadic");
    call_generic(c, im->fn);
}

void a64_native_call(cpu_t *c, uint64_t target) {
    uint64_t t = a64_tramp_target((const void *)(uintptr_t)target);
    if (t) target = t;                       // our own trampoline, handed back: straight to lifted code
    lifted_fn lf = rt_lookup(target);
    if (lf) { lf(c); return; }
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
