#include <signal.h>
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
#include <mach-o/dyld.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <mach/thread_status.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <malloc/malloc.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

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

// name: with the leading underscore. objc_retain and friends never take one (they're called a lot).
static int name_may_block(const char *name) {
    static const char *const block_takers[] = {"dispatch", "_block", "Block", "xpc_", "_os_", "_CF", "_NS", "_IO", "_MTL",
                                               "Handler", "Callback", "Notification", "Audio", "_AU", "_CG", "_GC", "_CV"};
    if (!strncmp(name, "_objc_retain", 12) || !strncmp(name, "_objc_release", 13) || !strncmp(name, "_objc_autorelease", 17)) return 0;
    if (!strncmp(name, "_objc", 5)) return 1;
    if (!strncmp(name, "_dispatch_semaphore", 19) || !strncmp(name, "_dispatch_get", 13) || !strncmp(name, "_dispatch_time", 14)) return 0;
    for (size_t i = 0; i < sizeof block_takers / sizeof *block_takers; i++)
        if (strstr(name, block_takers[i])) return 1;
    return 0;
}

// ---- hot simple imports ----------------------------------------------------------------------
// Imports lifted code calls tens of thousands of times a frame (memcpy, objc_retain/release,
// autorelease pools, OSAtomic*): called straight from the System V registers, without the
// generic path's argument copying and callback checks. Each pops its return address.
id objc_retain(id); void objc_release(id); id objc_autorelease(id);      // (libobjc exports these;
id objc_retainAutoreleasedReturnValue(id); id objc_autoreleaseReturnValue(id);   //  no public header)
void *objc_autoreleasePoolPush(void); void objc_autoreleasePoolPop(void *);
#define ARG(i) (c->gpr[(const int[]){RDI, RSI, RDX, RCX, R8, R9}[i]])
#define RET(v) do { c->gpr[RAX] = (uint64_t)(v); c->gpr[RSP] += 8; } while (0)
#define P(i) ((void *)(uintptr_t)ARG(i))
static void f_memcpy(cpu_t *c) { RET(memcpy(P(0), P(1), (size_t)ARG(2))); }
static void f_memmove(cpu_t *c) { RET(memmove(P(0), P(1), (size_t)ARG(2))); }
static void f_memset(cpu_t *c) { RET(memset(P(0), (int)ARG(1), (size_t)ARG(2))); }
static void f_memcmp(cpu_t *c) { RET((uint32_t)memcmp(P(0), P(1), (size_t)ARG(2))); }
static void f_strlen(cpu_t *c) { RET(strlen(P(0))); }
static void f_strcmp(cpu_t *c) { RET((uint32_t)strcmp(P(0), P(1))); }
static void f_objc_retain(cpu_t *c) { RET(objc_retain((id)P(0))); }
static void f_objc_release(cpu_t *c) { objc_release((id)P(0)); RET(0); }
static void f_objc_autorelease(cpu_t *c) { RET(objc_autorelease((id)P(0))); }
static void f_objc_retainAutoreleasedReturnValue(cpu_t *c) { RET(objc_retainAutoreleasedReturnValue((id)P(0))); }
static void f_objc_autoreleaseReturnValue(cpu_t *c) { RET(objc_autoreleaseReturnValue((id)P(0))); }
static void f_objc_autoreleasePoolPush(cpu_t *c) { RET(objc_autoreleasePoolPush()); }
static void f_objc_autoreleasePoolPop(cpu_t *c) { objc_autoreleasePoolPop(P(0)); RET(0); }
static void f_OSAtomicAdd32Barrier(cpu_t *c) { RET((uint32_t)__atomic_add_fetch((int32_t *)P(1), (int32_t)ARG(0), __ATOMIC_SEQ_CST)); }
static void f_OSAtomicAdd32(cpu_t *c) { RET((uint32_t)__atomic_add_fetch((int32_t *)P(1), (int32_t)ARG(0), __ATOMIC_RELAXED)); }
static void f_OSAtomicIncrement32Barrier(cpu_t *c) { RET((uint32_t)__atomic_add_fetch((int32_t *)P(0), 1, __ATOMIC_SEQ_CST)); }
static void f_OSAtomicDecrement32Barrier(cpu_t *c) { RET((uint32_t)__atomic_sub_fetch((int32_t *)P(0), 1, __ATOMIC_SEQ_CST)); }
static void f_OSAtomicCompareAndSwap32Barrier(cpu_t *c) {
    int32_t old = (int32_t)ARG(0);
    RET(__atomic_compare_exchange_n((int32_t *)P(2), &old, (int32_t)ARG(1), 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) ? 1 : 0);
}
static void f_OSAtomicCompareAndSwapPtrBarrier(cpu_t *c) {
    void *old = P(0);
    RET(__atomic_compare_exchange_n((void **)P(2), &old, P(1), 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) ? 1 : 0);
}
static void f_OSAtomicCompareAndSwap64Barrier(cpu_t *c) {
    int64_t old = (int64_t)ARG(0);
    RET(__atomic_compare_exchange_n((int64_t *)P(2), &old, (int64_t)ARG(1), 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) ? 1 : 0);
}
static void f_OSAtomicAdd64Barrier(cpu_t *c) { RET(__atomic_add_fetch((int64_t *)P(1), (int64_t)ARG(0), __ATOMIC_SEQ_CST)); }
static void f_OSMemoryBarrier(cpu_t *c) { __atomic_thread_fence(__ATOMIC_SEQ_CST); RET(0); }
static void f_pthread_getspecific(cpu_t *c) { RET(pthread_getspecific((pthread_key_t)ARG(0))); }
static void f_pthread_mutex_lock(cpu_t *c) { RET((uint32_t)pthread_mutex_lock((pthread_mutex_t *)P(0))); }
static void f_pthread_mutex_unlock(cpu_t *c) { RET((uint32_t)pthread_mutex_unlock((pthread_mutex_t *)P(0))); }
static void f_pthread_self(cpu_t *c) { RET(pthread_self()); }
#undef P
static const struct { const char *name; void (*fn)(cpu_t *); } fast_imports[] = {
#define F(n) {"_" #n, f_##n}
    F(memcpy), F(memmove), F(memset), F(memcmp), F(strlen), F(strcmp), F(objc_retain), F(objc_release),
    F(objc_autorelease), F(objc_retainAutoreleasedReturnValue), F(objc_autoreleaseReturnValue),
    F(objc_autoreleasePoolPush), F(objc_autoreleasePoolPop), F(OSAtomicAdd32Barrier), F(OSAtomicAdd32),
    F(OSAtomicIncrement32Barrier), F(OSAtomicDecrement32Barrier), F(OSAtomicCompareAndSwap32Barrier),
    F(OSAtomicCompareAndSwapPtrBarrier), F(OSAtomicCompareAndSwap64Barrier), F(OSAtomicAdd64Barrier),
    F(OSMemoryBarrier), F(pthread_getspecific), F(pthread_mutex_lock), F(pthread_mutex_unlock), F(pthread_self),
#undef F
};

void a64_classify(x_import *im) {
    static int nofast = -1;
    if (nofast < 0) nofast = getenv("GLADE_NO_FAST_IMPORTS") != NULL;
    for (size_t i = 0; !nofast && i < sizeof fast_imports / sizeof *fast_imports; i++)
        if (im->fn && !strcmp(im->name, fast_imports[i].name)) im->fast = fast_imports[i].fn;
    if (!strncmp(im->name, "_objc_msgSend", 13))    // 1, and what call_objc needs of the name
        im->objc = 1 | (strstr(im->name, "stret") ? 2 : 0) | (strstr(im->name, "Super") ? 4 : 0) |
                   (strstr(im->name, "fixup") ? 8 : 0) | (strstr(im->name, "Super2") ? 16 : 0);
    if (!im->fn) { im->kind = IMP_MISSING; return; }
    for (size_t i = 0; i < sizeof variadic / sizeof *variadic; i++)
        if (!strcmp(im->name, variadic[i].name)) { im->kind = IMP_VARIADIC; im->nfixed = variadic[i].nfixed; im->fmt = variadic[i].fmt; return; }
    for (size_t i = 0; i < sizeof valist / sizeof *valist; i++)
        if (!strcmp(im->name, valist[i].name)) { im->kind = IMP_VALIST; im->fmt = valist[i].fmt; im->nfixed = valist[i].ap; return; }
    const char *n = im->name + 1;
    if (strstr(n, "printf") || strstr(n, "scanf")) { im->kind = IMP_VALIST; im->fmt = 0; return; }   // unknown one: reports itself
    im->kind = IMP_GENERIC;
    // Blocks are only passed to a few families of C functions; checking every argument of every
    // other call (memcpy, pthread_*, ...) for one was a good part of a render thread's time.
    im->may_block = name_may_block(im->name);
    // The imports call_import (and what it calls) treats specially, by name: any other generic
    // one is called directly, without those name compares on every call.
    static const char *const special[] = {
        "____chkstk_darwin", "_NSLog", "_CFStringCreateWithFormat", "_CFStringAppendFormat", "_setjmp", "__setjmp",
        "_longjmp", "__longjmp", "_sigaction", "_pthread_create", "_thread_get_state", "_mprotect", "_mmap", "___sincosf_stret", "_AudioUnitSetProperty",
    };
    static const char *const special_prefix[] = {"_unw_", "_objc_msgSend", "__dyld_", "_dl", "_CMTime", "_CGRectGetMid", "_CGDisplay"};
    for (size_t i = 0; i < sizeof special / sizeof *special; i++)
        if (!strcmp(im->name, special[i])) return;
    for (size_t i = 0; i < sizeof special_prefix / sizeof *special_prefix; i++)
        if (!strncmp(im->name, special_prefix[i], strlen(special_prefix[i]))) return;
    im->plain = 1;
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
    if (v - a64_code_lo >= a64_code_hi - a64_code_lo) return 0;   // (most arguments: data, small ints)
    const x_image *im = a64_image_at(v);
    return im && v >= im->text_lo && v < im->text_hi;
}
static uint64_t wrap_code(uint64_t v, const char *what) {
    if (in_image_code(v) && rt_lookup(v)) return (uint64_t)(uintptr_t)a64_native_entry(v, what);
    return v;
}
static int readable_block(uint64_t v) {
    if (!v || (v & 7)) return 0;
    uint64_t gsp = a64_guest_sp();           // an image, the guest stack in use, or the heap
    if (a64_image_at(v)) return 1;
    // (on the guest stack: below the frame native code was last called from too, as the
    // arguments are looked at before that is updated for this call)
    if (gsp && v >= gsp - (8u << 20) && v < gsp + (8u << 20)) return 1;
    // Guest stacks live on their threads' native stacks: anywhere on this thread's stack.
    uint64_t top = (uint64_t)(uintptr_t)pthread_get_stackaddr_np(pthread_self()), size = pthread_get_stacksize_np(pthread_self());
    if (v < top && v + 32 <= top && v >= top - size) return 1;
    // The heap: the default zone only (malloc_size asks every zone, CoreAudio's and Metal's
    // allocators too, which made this most of a render thread's time). A block on the heap is in it.
    static malloc_zone_t *dz;
    if (!dz) dz = malloc_default_zone();
    return dz->size(dz, (const void *)(uintptr_t)v) >= 32;
}
static void wrap_args(a64_regs *in);
static void wrap_block(uint64_t v) {
    if (!block_isa[0]) {
        block_isa[0] = dlsym(RTLD_DEFAULT, "_NSConcreteStackBlock");
        block_isa[1] = dlsym(RTLD_DEFAULT, "_NSConcreteGlobalBlock");
        block_isa[2] = dlsym(RTLD_DEFAULT, "_NSConcreteMallocBlock");
    }
    static int trace = -1;
    if (trace < 0) trace = getenv("GLADE_A64_TRACE_BLOCKS") != NULL;
    if (!readable_block(v)) return;
    uint64_t *b = (uint64_t *)(uintptr_t)v;
    void *isa = (void *)(uintptr_t)b[0];
    if (isa != block_isa[0] && isa != block_isa[1] && isa != block_isa[2]) return;
    if (trace) fprintf(stderr, "[block] %#llx: isa %p flags %#x invoke %#llx desc %#llx\n", (unsigned long long)v, isa,
                       (unsigned)b[1], (unsigned long long)b[2], (unsigned long long)b[3]);
    b[2] = wrap_code(b[2], "block invoke");
    uint32_t flags = (uint32_t)b[1];
    uint64_t *desc = (uint64_t *)(uintptr_t)b[3];
    if ((flags & (1u << 25)) && desc && readable_block((uint64_t)(uintptr_t)desc)) {   // copy/dispose helpers
        desc[2] = wrap_code(desc[2], "block copy");
        desc[3] = wrap_code(desc[3], "block dispose");
    }
}
void a64_wrap_args(a64_regs *in) { wrap_args(in); }
void a64_wrap_args_mask(a64_regs *in, unsigned mask) {
    for (int k = 0; k < 8; k++)
        if (mask & (1u << k)) {
            in->x[k] = wrap_code(in->x[k], "callback");
            wrap_block(in->x[k]);
        }
}
static void wrap_args(a64_regs *in) {
    for (int k = 0; k < 8; k++) {
        in->x[k] = wrap_code(in->x[k], "callback");
        wrap_block(in->x[k]);
    }
}

static void call_generic_b(cpu_t *c, void *fn, int blocks);
static void call_generic(cpu_t *c, void *fn) { call_generic_b(c, fn, 1); }
static void call_generic_b(cpu_t *c, void *fn, int blocks) {
    a64_regs in, out;                        // (every field a64_call reads is set: no memset)
    in.x[8] = 0;
    for (int i = 0; i < 6; i++) in.x[i] = c->gpr[int_regs[i]];
    uint64_t sp = c->gpr[RSP];               // [sp] is the return address the lifted caller pushed
    in.x[6] = LD64(sp + 8);
    in.x[7] = LD64(sp + 16);
    // Integer arguments past the eighth: x86 has them in 8-byte stack slots after the seventh and
    // eighth, as arm64 does for 8-byte ones (UCKeyTranslate's pointers). Smaller ones arm64 packs
    // tighter: no such function is called. Passing a few slots more than the callee takes is harmless.
    in.nstack = 6;
    for (int i = 0; i < 6; i++) in.stack[i] = LD64(sp + 24 + 8 * i);
    for (int i = 0; i < 8; i++) memcpy(in.v[i], c->xmm[i], 16);
    if (blocks) wrap_args(&in);
    else for (int k = 0; k < 8; k++) in.x[k] = wrap_code(in.x[k], "callback");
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
static int format_kinds(const char *f, int scanf_, char *kinds, int max);
// objc_msgSend of a variadic method: nfixed integer arguments (self, _cmd, ...), the fmt_arg'th
// (1-based) an NSString format; the rest in 8-byte stack slots, from System V's registers and
// stack as the format says.
static void objc_variadic(cpu_t *c, void *fn, int nfixed, int fmt_arg) {
    a64_regs in, out;
    memset(&in, 0, sizeof in);
    uint64_t sp = c->gpr[RSP], sstk = sp + 8;
    int gi = 0, si = 0;
    for (int k = 0; k < nfixed; k++) in.x[k] = gi < 6 ? c->gpr[int_regs[gi++]] : (sstk += 8, LD64(sstk - 8));
    char kinds[32];
    int nk = 0;
    if (fmt_arg > 0) {
        id f = (id)(uintptr_t)in.x[fmt_arg - 1];
        const char *fmt = f ? ((const char *(*)(id, SEL))objc_msgSend)(f, sel_registerName("UTF8String")) : NULL;
        nk = fmt ? format_kinds(fmt, 0, kinds, 32) : 0;
        if (nk < 0) nk = 0;
    } else if (in.x[nfixed - 1]) {             // a nil-terminated list (-fmt_arg: items per entry)
        int g2 = gi;
        uint64_t s2 = sstk;
        for (int k = 0; nk < 31; k++) {
            uint64_t v = g2 < 6 ? c->gpr[int_regs[g2++]] : (s2 += 8, LD64(s2 - 8));
            kinds[nk++] = 'i';
            if (!v && (k + 1) % -fmt_arg == 0) break;   // the nil, in an object's place (key, object, ...)
        }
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
    a64_call(&in, fn, &out);
    a64_set_guest_sp(prev);
    c->gpr[RAX] = out.x[0];
    c->gpr[RDX] = out.x[1];
    memcpy(c->xmm[0], out.v[0], 16);
    c->gpr[RSP] = sp + 8;
}

// A frame meter (GLADE_FPS=1): each presentDrawable: is a frame. Once a second it logs the frame
// rate, the mean and the longest frame time, so a cutscene or an area can be measured as it runs.
static void frame_meter(void) {
    static int on = -1;
    static double last, start, worst, sum;
    static unsigned n;
    if (on < 0) on = getenv("GLADE_FPS") != NULL;
    if (!on) return;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    double t = ts.tv_sec + ts.tv_nsec * 1e-9;
    if (!start) { start = last = t; return; }
    double dt = t - last;
    last = t;
    if (dt > worst) worst = dt;
    sum += dt;
    if (++n, sum >= 1.0) {
        fprintf(stderr, "[fps] t=%.0f %.1f fps, mean %.1f ms, worst %.1f ms\n", t - start, n / sum, 1e3 * sum / n, 1e3 * worst);
        static int stats = -1;
        static double frames_acc;
        if (stats < 0) stats = getenv("GLADE_IMPORT_STATS") != NULL;
        frames_acc += n;
        if (stats && (int)(t - start) % 10 == 0) {   // the imports called most per frame since the last report
            static uint64_t *last;
            if (!last) last = calloc(x_nimports, sizeof *last);
            unsigned top[12] = {0};
            uint64_t d[12] = {0};
            for (unsigned i = 0; i < x_nimports; i++) {
                uint64_t v = x_imports[i].calls - last[i];
                for (int k = 0; k < 12; k++)
                    if (v > d[k]) {
                        memmove(&d[k + 1], &d[k], (11 - k) * sizeof *d);
                        memmove(&top[k + 1], &top[k], (11 - k) * sizeof *top);
                        d[k] = v, top[k] = i;
                        break;
                    }
                last[i] = x_imports[i].calls;
            }
            fprintf(stderr, "[imports] per frame:");
            for (int k = 0; k < 12 && d[k]; k++) fprintf(stderr, " %s %.0f", x_imports[top[k]].name, d[k] / frames_acc);
            fprintf(stderr, "\n");
            frames_acc = 0;
        }

        n = 0, sum = worst = 0;
    }
}

static int call_objc(cpu_t *c, x_import *im) {
    const char *n = im->name;
    if (!im->objc) return 0;
    int stret = im->objc & 2, super = im->objc & 4, fixup = im->objc & 8, super2 = im->objc & 16;
    int recv = stret ? RSI : RDI, selr = stret ? RDX : RSI;
    if (fixup) c->gpr[selr] = LD64(c->gpr[selr] + 8);   // {imp, sel}: its selector (registered at load)
    SEL sel = (SEL)(uintptr_t)c->gpr[selr];
    Class cls = Nil;
    if (super) {                             // struct objc_super { receiver; class (current, for Super2) }
        uint64_t sup = c->gpr[recv];
        cls = (Class)(uintptr_t)LD64(sup + 8);
        if (super2) cls = class_getSuperclass(cls);
    } else if (c->gpr[recv]) {
        cls = object_getClass((id)(uintptr_t)c->gpr[recv]);
    }
    static void *super2_fn;
    if (!super2_fn) super2_fn = dlsym(RTLD_DEFAULT, "objc_msgSendSuper2");
    void *fn = super ? (super2 ? super2_fn : (void *)objc_msgSendSuper) : (void *)objc_msgSend;
    // What a (class, selector) needs is looked up once per thread: its type encoding and whether
    // it is one of the special kinds below (class_getInstanceMethod and the name checks on every
    // message were a good share of the render thread's time).
    enum { K_PLAIN = 1, K_OTHER, K_PRESENT };
    static __thread struct { Class cls; SEL sel; const char *types; int kind; } mcache[1024];
    unsigned ck = (unsigned)((((uintptr_t)cls >> 3) ^ ((uintptr_t)sel >> 3) * 31) & 1023);
    const char *types;
    if (mcache[ck].cls == cls && mcache[ck].sel == sel && mcache[ck].kind) {
        types = mcache[ck].types;
        if (mcache[ck].kind == K_PLAIN && types && !stret) {
            if (!a64_call_typed(c, fn, types)) return 1;
        }
        if (mcache[ck].kind == K_PRESENT) frame_meter();
    } else {
        Method m = cls ? class_getInstanceMethod(cls, sel) : NULL;
        types = m ? method_getTypeEncoding(m) : NULL;
        mcache[ck].cls = cls, mcache[ck].sel = sel, mcache[ck].types = types, mcache[ck].kind = K_OTHER;
    }
    // A variadic method (stringWithFormat:, appendFormat:, ...): its type encoding has no varargs,
    // which arm64 passes on the stack, laid out by the format (an NSString).
    const char *sname = sel_getName(sel);
    int present = sname[0] == 'p' && !strcmp(sname, "presentDrawable:");
    if (present && mcache[ck].kind != K_PRESENT) frame_meter();
    size_t sl0 = strlen(sname);
    static const char *const fmt_ends[] = {"WithFormat:", "format:", "appendFormat:", "AppendingFormat:"};
    int is_fmt = 0;
    for (unsigned i = 0; i < sizeof fmt_ends / sizeof *fmt_ends; i++) {
        size_t el = strlen(fmt_ends[i]);
        if (sl0 >= el && !strcmp(sname + sl0 - el, fmt_ends[i]) && (sl0 == el || sname[sl0 - el - 1] != 'l' || i)) is_fmt = 1;
    }
    if (!stret && is_fmt) {                  // the format is the last named argument
        int nfixed = 2;
        for (const char *q = sname; *q; q++) nfixed += *q == ':';
        uint64_t f = nfixed <= 6 ? c->gpr[int_regs[nfixed - 1]] : 0;
        if (f > 0x10000 && !(f & 7)) { objc_variadic(c, fn, nfixed, nfixed); return 1; }
    }
    // nil-terminated lists (arrayWithObjects:, dictionaryWithObjectsAndKeys:, ...): the first
    // object is the last named argument; the rest, up to and with the nil, go on the stack.
    size_t sl = strlen(sname);
    if (!stret && sl > 8 && (!strcmp(sname + sl - 8, "Objects:") || !strcmp(sname + sl - 15, "ObjectsAndKeys:"))) {
        int nfixed = 2;
        for (const char *q = sname; *q; q++) nfixed += *q == ':';
        objc_variadic(c, fn, nfixed, -(int)(strstr(sname, "AndKeys:") ? 2 : 1));
        return 1;
    }
    if (mcache[ck].cls == cls && mcache[ck].sel == sel)   // nothing special: the cached fast path next time
        mcache[ck].kind = present ? K_PRESENT : K_PLAIN;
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

// ---- the dynamic loader, as the x86 images see it ------------------------------------------
// They are invisible to dyld here, so: dlopen of GameAssembly.dylib (the bridge, lifted) gives a
// handle of ours; dlsym finds the x86 images' symbols (and native ones); dladdr names their
// addresses; the image list has them after the native images.
#define X86_HANDLE ((uint64_t)0x7838365f696d67ull)   // "x86_img"
static int call_dyld(cpu_t *c, x_import *im) {
    // Image-load callbacks (Unity's crash reporter tracks the loaded images): not registered.
    // They'd be told about native arm64 images, and the reporter can't report on lifted code.
    if (!strcmp(im->name, "__dyld_register_func_for_add_image") || !strcmp(im->name, "__dyld_register_func_for_remove_image")) {
        c->gpr[RSP] += 8;
        return 1;
    }
    const char *n = im->name;
    uint64_t a0 = c->gpr[RDI], a1 = c->gpr[RSI];
    uint64_t r;
    if (!strcmp(n, "_dlopen") && a0 && strstr((const char *)(uintptr_t)a0, "GameAssembly.dylib")) {
        extern void (*a64_bridge_open)(void) __attribute__((weak));   // the host's (not every program has one)
        if (!&a64_bridge_open || !a64_bridge_open) return 0;      // no bridge linked in: the native dlopen fails it
        a64_bridge_open();
        r = X86_HANDLE;
    }
    else if (!strcmp(n, "_dlsym") && (a0 == X86_HANDLE || (r = (uint64_t)(uintptr_t)dlsym((void *)(uintptr_t)a0, (const char *)(uintptr_t)a1)) == 0)) {
        char us[512];
        snprintf(us, sizeof us, "_%s", (const char *)(uintptr_t)a1);
        r = 0;
        for (unsigned i = 0; i < a64_nimages && !r; i++) r = x_symbol(a64_images[i], us);
    } else if (!strcmp(n, "_dlsym")) {
        /* found natively (r set above) */
    } else if (!strcmp(n, "_dlclose") && a0 == X86_HANDLE) r = 0;
    else if (!strcmp(n, "_dladdr") && a64_image_at(a0)) {
        const x_image *xi = a64_image_at(a0);
        Dl_info *di = (Dl_info *)(uintptr_t)a1;
        memset(di, 0, sizeof *di);
        di->dli_fname = xi->path;
        di->dli_fbase = (void *)(uintptr_t)(xi->base + xi->seg_addr[0]);
        r = 1;
    } else if (!strcmp(n, "__dyld_image_count")) r = _dyld_image_count() + a64_nimages;
    else if (!strncmp(n, "__dyld_get_image_", 17) && a0 >= _dyld_image_count() && a0 - _dyld_image_count() < a64_nimages) {
        const x_image *xi = a64_images[a0 - _dyld_image_count()];
        if (strstr(n, "name")) r = (uint64_t)(uintptr_t)xi->path;
        else if (strstr(n, "header")) r = xi->base + xi->seg_addr[0];
        else if (strstr(n, "slide")) r = xi->base;
        else return 0;
    } else return 0;
    c->gpr[RAX] = r;
    c->gpr[RSP] += 8;                        // the callee's ret
    return 1;
}

// Memory: x86 code never runs natively here, so executable permission is dropped (an RWX request
// would be refused). GameAssembly.dll can't have its preferred base on arm64 (the shared cache is
// there): a mapping asked for at that base is the PE loader's, and where it lands is the slide its
// lifted code needs (the host registers it then).
uint64_t a64_pe_preferred;
void (*a64_pe_mapped)(uint64_t base, uint64_t size);
int (*a64_late_image)(uint64_t target);   // the host: registers a plug-in DLL's lifted code on its first call
static void fix_memory_call(cpu_t *c, x_import *im) {
    const char *n = im->name;
    if (!strcmp(n, "_mprotect") || !strcmp(n, "_mmap")) c->gpr[RDX] &= ~4ull;   // PROT_EXEC
}

// thread_get_state with x86_THREAD_STATE64 (the GC's GetThreadContext, on a suspended thread): the
// thread's registers are arm64 ones, holding lifted code's values. They are written into its stack
// below its stack pointer (past the red zone) and that address is reported as rsp, so a scan
// from "rsp" to the stack top covers the registers, the host frames and the guest stack.
typedef struct {                             // x86_thread_state64_t (not in the arm64 SDK)
    uint64_t __rax, __rbx, __rcx, __rdx, __rdi, __rsi, __rbp, __rsp, __r8, __r9, __r10, __r11, __r12, __r13, __r14, __r15,
             __rip, __rflags, __cs, __fs, __gs;
} x86_state64;
static int call_thread_state(cpu_t *c, x_import *im) {
    if (strcmp(im->name, "_thread_get_state") || c->gpr[RSI] != 4) return 0;   // x86_THREAD_STATE64
    arm_thread_state64_t a;
    mach_msg_type_number_t n = ARM_THREAD_STATE64_COUNT;
    kern_return_t kr = thread_get_state((thread_act_t)c->gpr[RDI], ARM_THREAD_STATE64, (thread_state_t)&a, &n);
    if (kr == KERN_SUCCESS) {
        uint64_t sp = arm_thread_state64_get_sp(a), dump = (sp - 512 - 31 * 8) & ~15ull;
        memcpy((void *)(uintptr_t)dump, a.__x, 29 * 8);
        ((uint64_t *)(uintptr_t)dump)[29] = arm_thread_state64_get_fp(a);
        ((uint64_t *)(uintptr_t)dump)[30] = arm_thread_state64_get_lr(a);
        x86_state64 *x = (x86_state64 *)(uintptr_t)c->gpr[RDX];
        memset(x, 0, sizeof *x);
        x->__rax = a.__x[0], x->__rbx = a.__x[19], x->__rcx = a.__x[1], x->__rdx = a.__x[2];
        x->__rdi = a.__x[3], x->__rsi = a.__x[4], x->__rbp = a.__x[20], x->__r8 = a.__x[5];
        x->__r9 = a.__x[6], x->__r10 = a.__x[7], x->__r11 = a.__x[8], x->__r12 = a.__x[21];
        x->__r13 = a.__x[22], x->__r14 = a.__x[23], x->__r15 = a.__x[24];
        x->__rsp = dump;
        x->__rip = arm_thread_state64_get_pc(a);
        *(mach_msg_type_number_t *)(uintptr_t)c->gpr[RCX] = sizeof(x86_state64) / 4;
    }
    c->gpr[RAX] = (uint64_t)kr;
    c->gpr[RSP] += 8;
    return 1;
}

// pthread_create from lifted code: the new thread's guest stack lives on its own stack (reverse.c),
// so give it room: at least 16 MB.
static void fix_thread_create(cpu_t *c, x_import *im, pthread_attr_t *mine) {
    if (strcmp(im->name, "_pthread_create")) return;
    pthread_attr_t *attr = (pthread_attr_t *)(uintptr_t)c->gpr[RSI];
    size_t size = 0;
    if (attr) pthread_attr_getstacksize(attr, &size);
    if (size >= (16u << 20)) return;
    if (attr) { pthread_attr_setstacksize(attr, 16u << 20); return; }
    pthread_attr_init(mine);
    pthread_attr_setstacksize(mine, 16u << 20);
    c->gpr[RSI] = (uint64_t)(uintptr_t)mine;
}

// Can n bytes at a be read? (an address a call goes to may be anything)
#include <mach/mach.h>
#include <mach/mach_vm.h>
static int a64_readable(uint64_t a, size_t n) {
    mach_vm_address_t addr = a;
    mach_vm_size_t size = 0;
    vm_region_basic_info_data_64_t info;
    mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t obj;
    if (mach_vm_region(mach_task_self(), &addr, &size, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info, &cnt, &obj)) return 0;
    return addr <= a && a + n <= addr + size && (info.protection & VM_PROT_READ);
}

static void objc_variadic(cpu_t *c, void *fn, int nfixed, int fmt_arg);
static int call_objc(cpu_t *c, x_import *im);
static void call_import_inner(cpu_t *c, x_import *im);
// GLADE_SLOW_CALLS=<ms>: debugging, log native calls taking longer than that (with the message's
// selector for objc_msgSend), to see what a stall is made of.
static void call_import(cpu_t *c, x_import *im) {
    static double slow = -1;
    if (slow < 0) { const char *e = getenv("GLADE_SLOW_CALLS"); slow = e ? atof(e) / 1e3 : 0; }
    if (!slow) { call_import_inner(c, im); return; }
    const char *what = im->name;
    if (im->objc) {
        uint64_t s = c->gpr[im->objc & 2 ? RDX : RSI];
        if (im->objc & 8) s = LD64(s + 8);
        what = sel_getName((SEL)(uintptr_t)s);
    }
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    call_import_inner(c, im);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double dt = (t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) * 1e-9;
    if (dt > slow) {
        char tn[64] = "";
        pthread_getname_np(pthread_self(), tn, sizeof tn);
        fprintf(stderr, "[slow] %.1f ms %s (%s)\n", dt * 1e3, what, tn);
    }
}
static void call_import_inner(cpu_t *c, x_import *im) {
    im->calls++;
    if (im->fast) {                          // (callbacks from it, e.g. a dealloc that objc_release
        uint64_t prev = a64_guest_sp();      //  runs, continue below this frame, as in call_generic)
        a64_set_guest_sp(c->gpr[RSP]);
        im->fast(c);
        a64_set_guest_sp(prev);
        return;
    }
    if (im->plain) { call_generic_b(c, im->fn, im->may_block); return; }
    if (im->objc && call_objc(c, im)) return;
    // ___chkstk_darwin (____chkstk_darwin as a symbol) probes the stack pages below rsp for a frame of rax bytes and returns with
    // rax unchanged (its own convention, not the ABI's). Guest stacks are allocated up front: just
    // return, keeping rax.
    if (!strcmp(im->name, "____chkstk_darwin")) { c->gpr[RSP] += 8; return; }
    if (a64_unwind_import(c, im->name)) return;
    // C functions with an NSString/CFString format and varargs.
    if (!strcmp(im->name, "_NSLog")) { objc_variadic(c, im->fn, 1, 1); return; }
    if (!strcmp(im->name, "_CFStringCreateWithFormat")) { objc_variadic(c, im->fn, 3, 3); return; }
    if (!strcmp(im->name, "_CFStringAppendFormat")) { objc_variadic(c, im->fn, 3, 3); return; }
    // C functions taking or returning structs, which the two ABIs pass differently (CMTime is 24
    // bytes: memory on x86, by pointer on arm64; CGRect is an HFA on arm64): by type encoding.
    static const struct { const char *name, *types; } c_typed[] = {
#define CMT "{?=qiIq}"
#define CGR "{CGRect={CGPoint=dd}{CGSize=dd}}"
        {"_CMTimeRangeMake", "{?=" CMT CMT "}" CMT CMT}, {"_CMTimeMake", CMT "qi"}, {"_CMTimeMakeWithSeconds", CMT "di"},
        {"_CMTimeMultiply", CMT CMT "i"}, {"_CMTimeMultiplyByFloat64", CMT CMT "d"}, {"_CMTimeCompare", "i" CMT CMT},
        {"_CMTimeGetSeconds", "d" CMT}, {"_CGRectGetMidX", "d" CGR}, {"_CGRectGetMidY", "d" CGR},
        {"_CGDisplayBounds", CGR "I"}, {"_CGDisplayScreenSize", "{CGSize=dd}I"},
        // {sin, cos} of a float: packed in xmm0 on x86, s0 and s1 on arm64 (every rotation Unity
        // builds from angles goes through it).
        {"___sincosf_stret", "{?=ff}f"},
#undef CMT
#undef CGR
    };
    for (unsigned i = 0; i < sizeof c_typed / sizeof *c_typed; i++)
        if (!strcmp(im->name, c_typed[i].name) && im->fn && !a64_call_typed(c, im->fn, c_typed[i].types)) return;
    // setjmp/longjmp from lifted code: setjmp records the x86 callee-saved registers, rsp after
    // its return and the return address in the (guest's, large enough) jmp_buf; longjmp resumes
    // there, as an exception does: the lifted function has the return address as a resume point
    // (unityrun.py's setjmp_resume_points).
    if (!strcmp(im->name, "_setjmp") || !strcmp(im->name, "__setjmp")) {
        uint64_t *jb = (uint64_t *)(uintptr_t)c->gpr[RDI], sp = c->gpr[RSP];
        jb[0] = c->gpr[RBX], jb[1] = c->gpr[RBP], jb[2] = c->gpr[R12], jb[3] = c->gpr[R13];
        jb[4] = c->gpr[R14], jb[5] = c->gpr[R15], jb[6] = sp + 8, jb[7] = LD64(sp);
        c->gpr[RAX] = 0;
        c->gpr[RSP] = sp + 8;
        return;
    }
    if (!strcmp(im->name, "_longjmp") || !strcmp(im->name, "__longjmp")) {
        const uint64_t *jb = (const uint64_t *)(uintptr_t)c->gpr[RDI];
        cpu_t ctx = *c;
        ctx.gpr[RBX] = jb[0], ctx.gpr[RBP] = jb[1], ctx.gpr[R12] = jb[2], ctx.gpr[R13] = jb[3];
        ctx.gpr[R14] = jb[4], ctx.gpr[R15] = jb[5], ctx.gpr[RSP] = jb[6];
        ctx.gpr[RAX] = (uint32_t)c->gpr[RSI] ? (uint32_t)c->gpr[RSI] : 1;
        rt_resume(&ctx, jb[7]);
    }
    // A signal handler in an x86 image would get an arm64 ucontext where it reads an x86 one (the
    // bridge turns faults into SEH exceptions from mcontext's registers; Unity's crash reporter
    // records the thread): not supported yet, so such handlers aren't installed and a fault or
    // trap is reported as it happens.
    if (!strcmp(im->name, "_sigaction") && c->gpr[RSI]) {
        uint64_t h = LD64(c->gpr[RSI]);
        if (h > 1 && (rt_lookup(h) || a64_image_at(h))) {    // (SIG_DFL and SIG_IGN are 0 and 1)
            fprintf(stderr, "[thunk] sigaction(%d) with a lifted handler: not installed\n", (int)c->gpr[RDI]);
            c->gpr[RAX] = 0;
            c->gpr[RSP] += 8;
            return;
        }
    }
    if (call_dyld(c, im)) return;
    pthread_attr_t thread_attr;
    fix_thread_create(c, im, &thread_attr);
    if (call_thread_state(c, im)) return;
    fix_memory_call(c, im);
    // AudioUnitSetProperty with a callback struct (SetRenderCallback 23, SetInputCallback 2005):
    // the function pointer is inside the struct, not an argument, so it's wrapped here (in a
    // copy: the unit copies the struct in).
    if (!strcmp(im->name, "_AudioUnitSetProperty") && (c->gpr[RSI] == 23 || c->gpr[RSI] == 2005) && c->gpr[R8] && c->gpr[R9] >= 16) {
        uint64_t cb[2] = {LD64(c->gpr[R8]), LD64(c->gpr[R8] + 8)};
        cb[0] = wrap_code(cb[0], "audio unit callback");
        uint64_t orig = c->gpr[R8];
        c->gpr[R8] = (uint64_t)(uintptr_t)cb;
        call_generic(c, im->fn);
        (void)orig;
        return;
    }
    if (!strcmp(im->name, "_mmap") && a64_pe_preferred && c->gpr[RDI] == a64_pe_preferred) {
        uint64_t size = c->gpr[RSI];
        call_generic(c, im->fn);
        if (c->gpr[RAX] != ~0ull && a64_pe_mapped) a64_pe_mapped(c->gpr[RAX], size);
        return;
    }
    if (call_objc(c, im)) return;
    if (im->kind == IMP_MISSING) unsupported(im, "no native function of that name");
    if (im->kind == IMP_VALIST) { call_valist(c, im); return; }
    if (im->kind == IMP_VARIADIC) { call_variadic(c, im); return; }
    call_generic(c, im->fn);
}

// Addresses the host handles itself (code that can't be lifted, such as the bridge's SEH context
// restore, which jumps into the middle of a function).
static struct { uint64_t addr; void (*fn)(cpu_t *); } intercepts[16];
static unsigned nintercepts;
void a64_intercept(uint64_t addr, void (*fn)(cpu_t *)) {
    if (addr && nintercepts < 16) intercepts[nintercepts].addr = addr, intercepts[nintercepts++].fn = fn;
}

static int name_may_block(const char *name);
// 0: not native code; 1: a native function; 2: one that may take a block.
static uint64_t native_kind(uint64_t target) {
    static struct { uint64_t addr, kind; } tab[8192];
    static pthread_mutex_t lk = PTHREAD_MUTEX_INITIALIZER;
    unsigned h = (unsigned)((target >> 2) * 0x9e3779b1u) & 8191;
    for (unsigned k = h, n = 0; n < 8192; k = (k + 1) & 8191, n++) {
        uint64_t a = __atomic_load_n(&tab[k].addr, __ATOMIC_ACQUIRE);
        if (a == target) return tab[k].kind;
        if (!a) break;
    }
    if (!x_is_native_code((const void *)(uintptr_t)target)) return 0;
    Dl_info di;
    char name[256] = "_";
    if (dladdr((const void *)(uintptr_t)target, &di) && di.dli_sname) snprintf(name + 1, sizeof name - 1, "%s", di.dli_sname);
    uint64_t kind = name[1] && !name_may_block(name) ? 1 : 2;   // (no name: checked, to be safe)
    pthread_mutex_lock(&lk);
    for (unsigned k = h, n = 0; n < 8192; k = (k + 1) & 8191, n++) {
        if (tab[k].addr == target) break;
        if (!tab[k].addr) { tab[k].kind = kind; __atomic_store_n(&tab[k].addr, target, __ATOMIC_RELEASE); break; }
    }
    pthread_mutex_unlock(&lk);
    return kind;
}

// Where a call target ended up being an import (its marker, or a stub in an image that jumps to
// one): per thread, so the stub is followed once, not on every call.
static __thread struct { uint64_t target; x_import *im; } import_cache[1024];
void a64_native_call(cpu_t *c, uint64_t target) {
    unsigned ck = (unsigned)((target >> 2) ^ (target >> 12)) & 1023;
    static int nocache = -1;
    if (nocache < 0) nocache = getenv("GLADE_NO_FAST_IMPORTS") != NULL;
    if (!nocache && import_cache[ck].target == target) { call_import(c, import_cache[ck].im); return; }
    uint64_t orig = target;
    for (unsigned i = 0; i < nintercepts; i++)
        if (intercepts[i].addr == target) { intercepts[i].fn(c); return; }
    uint64_t t = a64_tramp_target((const void *)(uintptr_t)target);
    if (t) target = t;                       // our own trampoline, handed back: straight to lifted code
    lifted_fn lf = rt_lookup(target);
    if (lf) { lf(c); return; }
    for (int hops = 0; hops < 4; hops++) {
        if (target - x_marker_base < 16ull * x_nimports) {
            x_import *im = &x_imports[(target - x_marker_base) / 16];
            import_cache[ck].target = orig, import_cache[ck].im = im;
            call_import(c, im);
            return;
        }
        // A stub (jmp [rip + slot]) in the image: follow its pointer, bound to an import marker
        // or to lifted code.
        const x_image *im = a64_image_at(target);
        if (im) {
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
    // called as a C function with the generic register mapping. Whether it may take a block (by
    // its name, as for imports) is worked out once per address.
    if (a64_late_image && a64_late_image(target)) {   // in a plug-in DLL mapped since: its table is in now
        lifted_fn lf2 = rt_lookup(target);
        if (lf2) { lf2(c); return; }
    }
    uint64_t nk = native_kind(target);
    if (nk) {
        call_generic_b(c, (void *)(uintptr_t)target, nk == 2);
        return;
    }
    // Code made at run time, which can't have been lifted: the bridge's stub for functions of
    // the plugins it stands in for (loader/shims.c: xor eax, eax; xorps xmm0, xmm0; ret).
    static const uint8_t ret0[6] = {0x31, 0xc0, 0x0f, 0x57, 0xc0, 0xc3};
    if (!a64_image_at(target) && a64_readable(target, 6) && !memcmp((const void *)(uintptr_t)target, ret0, 6)) {
        c->gpr[RAX] = 0;
        memset(c->xmm[0], 0, 16);
        c->gpr[RSP] += 8;
        return;
    }
    const x_image *im = a64_image_at(target);
    if (im)
        fprintf(stderr, "[thunk] call to %s+%#llx: not lifted\n", strrchr(im->path, '/') + 1, (unsigned long long)(target - im->base));
    else
        fprintf(stderr, "[thunk] call to %#llx: neither lifted code nor an import\n", (unsigned long long)target);
    abort();
}
