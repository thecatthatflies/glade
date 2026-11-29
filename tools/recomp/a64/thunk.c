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
// fmt: the 1-based argument holding a printf format (0: integer arguments only, -1: a scanf format).
static const struct { const char *name; int nfixed, fmt; } variadic[] = {
    {"_printf", 1, 1}, {"_fprintf", 2, 2}, {"_sprintf", 2, 2}, {"_snprintf", 3, 3}, {"_asprintf", 2, 2}, {"_dprintf", 2, 2},
    {"_sscanf", 2, -2}, {"_fscanf", 2, -2}, {"_scanf", 1, -1}, {"_syslog", 2, 2}, {"_open", 2, 0}, {"_openat", 3, 0},
    {"_fcntl", 2, 0}, {"_ioctl", 2, 0}, {"_execl", 2, 0}, {"_execlp", 2, 0},
    {"___sprintf_chk", 4, 4}, {"___snprintf_chk", 5, 5}, {"___fprintf_chk", 3, 3}, {"___printf_chk", 2, 2},
};
// va_list functions: the 1-based arguments of the format and of the va_list.
static const struct { const char *name; int fmt, ap; } valist[] = {
    {"_vprintf", 1, 2}, {"_vfprintf", 2, 3}, {"_vsprintf", 2, 3}, {"_vsnprintf", 3, 4}, {"_vasprintf", 2, 3},
    {"_vdprintf", 2, 3}, {"_vsyslog", 2, 3}, {"___vsprintf_chk", 4, 5}, {"___vsnprintf_chk", 5, 6},
    {"_vsscanf", -2, 3}, {"_vfscanf", -2, 3},
};

void a64_classify(x_import *im) {
    if (!im->fn) { im->kind = IMP_MISSING; return; }
    for (size_t i = 0; i < sizeof variadic / sizeof *variadic; i++)
        if (!strcmp(im->name, variadic[i].name)) { im->kind = IMP_VARIADIC; im->nfixed = variadic[i].nfixed; im->fmt = variadic[i].fmt; return; }
    for (size_t i = 0; i < sizeof valist / sizeof *valist; i++)
        if (!strcmp(im->name, valist[i].name)) { im->kind = IMP_VALIST; im->fmt = valist[i].fmt; im->nfixed = valist[i].ap; return; }
    const char *n = im->name + 1;
    if (strstr(n, "printf") || strstr(n, "scanf")) { im->kind = IMP_VALIST; im->fmt = 0; return; }   // unknown one: reports itself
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

// ---- variadic calls ----------------------------------------------------------------------
// The kinds of a format's arguments, in order: 'i' (an integer or pointer: an 8-byte slot either
// way) or 'd' (a double). scanf formats take pointers only.
static int format_kinds(const char *f, int scanf_, char *kinds, int max) {
    int n = 0;
    for (; *f && n < max; f++) {
        if (*f != '%') continue;
        f++;
        if (*f == '%') continue;
        if (scanf_) {
            if (*f == '*') { while (*f && !strchr("diouxXeEfgGaAscpn[", *f)) f++; continue; }   // assigned nowhere
            while (*f && !strchr("diouxXeEfFgGaAscpn[@", *f)) f++;
            if (*f == '[') { f++; if (*f == ']') f++; while (*f && *f != ']') f++; }
            kinds[n++] = 'i';
            continue;
        }
        while (*f && strchr("-+ #0'", *f)) f++;
        if (*f == '*') { kinds[n++] = 'i'; f++; } else while (*f >= '0' && *f <= '9') f++;
        if (*f == '.') { f++; if (*f == '*') { kinds[n++] = 'i'; f++; } else while (*f >= '0' && *f <= '9') f++; }
        int longdouble = 0;
        while (*f && strchr("hlqLjzt", *f)) { if (*f == 'L') longdouble = 1; f++; }
        if (!*f || n >= max) break;
        if (strchr("eEfFgGaA", *f)) { if (longdouble) return -1; kinds[n++] = 'd'; }
        else if (strchr("diouxXcspn@CSDUO", *f)) kinds[n++] = 'i';
    }
    return n;
}

// Fixed arguments in registers as usual; every variadic one in an 8-byte stack slot (Apple). The
// variadic arguments come from System V's next integer and xmm registers, then its stack area
// (shared, in order), as the format says, or as integers when there is no format.
static void call_variadic(cpu_t *c, x_import *im) {
    a64_regs in, out;
    memset(&in, 0, sizeof in);
    uint64_t sp = c->gpr[RSP], sstk = sp + 8;
    int gi = 0, si = 0;
    for (int k = 0; k < im->nfixed; k++) in.x[k] = c->gpr[int_regs[gi++]];   // fixed: integers here
    char kinds[32];
    int nk;
    if (im->fmt) {
        const char *fmt = (const char *)(uintptr_t)in.x[abs(im->fmt) - 1];
        nk = fmt ? format_kinds(fmt, im->fmt < 0, kinds, 32) : 0;
        if (nk < 0) unsupported(im, "long double in a format");
    } else {
        nk = 6 - gi + 4;                     // integers: what's left in registers, and a few slots
        memset(kinds, 'i', nk);
    }
    for (int k = 0; k < nk; k++) {
        uint64_t v;
        if (kinds[k] == 'd') { if (si < 8) memcpy(&v, c->xmm[si++], 8); else { v = LD64(sstk); sstk += 8; } }
        else if (gi < 6) v = c->gpr[int_regs[gi++]];
        else { v = LD64(sstk); sstk += 8; }
        in.stack[in.nstack++] = v;
    }
    wrap_args(&in);
    uint64_t prev = a64_guest_sp();
    a64_set_guest_sp(sp);
    a64_call(&in, im->fn, &out);
    a64_set_guest_sp(prev);
    c->gpr[RAX] = out.x[0];
    c->gpr[RDX] = out.x[1];
    c->gpr[RSP] = sp + 8;
}

// A System V va_list ({gp_offset, fp_offset, overflow area, register save area}) rewritten as an
// arm64 one (8-byte slots) by the format; the call is otherwise a plain register copy.
static void call_valist(cpu_t *c, x_import *im) {
    if (!im->fmt) unsupported(im, "takes a va_list (format position unknown)");
    uint64_t args[6];
    for (int k = 0; k < 6; k++) args[k] = c->gpr[int_regs[k]];
    const char *fmt = (const char *)(uintptr_t)args[abs(im->fmt) - 1];
    uint8_t *ap = (uint8_t *)(uintptr_t)args[im->nfixed - 1];
    char kinds[64];
    int nk = fmt ? format_kinds(fmt, im->fmt < 0, kinds, 64) : 0;
    if (nk < 0) unsupported(im, "long double in a format");
    static __thread uint64_t slots[64];
    uint32_t gp, fp;
    memcpy(&gp, ap, 4);
    memcpy(&fp, ap + 4, 4);
    uint64_t over = LD64((uint64_t)(uintptr_t)ap + 8), save = LD64((uint64_t)(uintptr_t)ap + 16);
    for (int k = 0; k < nk; k++) {
        if (kinds[k] == 'd') { if (fp < 176) { slots[k] = LD64(save + fp); fp += 16; } else { slots[k] = LD64(over); over += 8; } }
        else if (gp < 48) { slots[k] = LD64(save + gp); gp += 8; }
        else { slots[k] = LD64(over); over += 8; }
    }
    c->gpr[int_regs[im->nfixed - 1]] = (uint64_t)(uintptr_t)slots;
    call_generic(c, im->fn);
}

static void call_import(cpu_t *c, x_import *im) {
    im->calls++;
    if (call_objc(c, im)) return;
    if (im->kind == IMP_MISSING) unsupported(im, "no native function of that name");
    if (im->kind == IMP_VALIST) { call_valist(c, im); return; }
    if (im->kind == IMP_VARIADIC) { call_variadic(c, im); return; }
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
