// Native code calling lifted code: a reverse trampoline (tramp.S) per target, handing out native
// function pointers that enter the lifted function with the arguments moved from AAPCS64 into
// System V registers. Each thread entering lifted code from native code gets a guest stack: the
// one it is already using when native code called back from inside lifted code, else its own.
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "a64.h"

#define NTRAMP 8192
#define GUEST_STACK (8u << 20)
extern char a64_tramps[];

typedef struct { uint64_t target; const char *what, *types; } tramp_t;
static tramp_t tramps[NTRAMP];
static unsigned ntramps;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

// The guest stack pointer of the innermost lifted code this thread left for native code (0: none).
static pthread_key_t guest_sp_key, own_stack_key;   // own_stack: the top of this thread's own
static pthread_once_t once = PTHREAD_ONCE_INIT;      // guest stack, made on its first entry
static void make_key(void) { pthread_key_create(&guest_sp_key, NULL); pthread_key_create(&own_stack_key, NULL); }

void a64_set_guest_sp(uint64_t sp) { pthread_once(&once, make_key); pthread_setspecific(guest_sp_key, (void *)(uintptr_t)sp); }
uint64_t a64_guest_sp(void) { pthread_once(&once, make_key); return (uint64_t)(uintptr_t)pthread_getspecific(guest_sp_key); }

void *a64_native_entry_typed(uint64_t target, const char *types, const char *what) {
    pthread_mutex_lock(&lock);
    for (unsigned i = 0; i < ntramps; i++)
        if (tramps[i].target == target && (tramps[i].types == types || (types && tramps[i].types && !strcmp(tramps[i].types, types)))) {
            pthread_mutex_unlock(&lock);
            return a64_tramps + 8 * i;
        }
    if (ntramps == NTRAMP) { fprintf(stderr, "[reverse] out of trampolines\n"); abort(); }
    unsigned i = ntramps++;
    tramps[i] = (tramp_t){target, what, types};
    pthread_mutex_unlock(&lock);
    return a64_tramps + 8 * i;
}

void *a64_native_entry(uint64_t target, const char *what) { return a64_native_entry_typed(target, NULL, what); }

uint64_t a64_tramp_target(const void *p) {     // a trampoline's lifted target (0: not one)
    uint64_t off = (uint64_t)((const char *)p - a64_tramps);
    return off < 8ull * NTRAMP && !(off & 7) && off / 8 < ntramps ? tramps[off / 8].target : 0;
}

static const int int_regs[6] = {RDI, RSI, RDX, RCX, R8, R9};

void a64_reverse(uint64_t i, a64_regs *r) {
    const tramp_t *t = &tramps[i];
    lifted_fn f = rt_lookup(t->target);
    if (!f) { fprintf(stderr, "[reverse] %s: %#llx isn't lifted\n", t->what ? t->what : "callback", (unsigned long long)t->target); abort(); }
    uint64_t outer = a64_guest_sp(), sp = outer;
    if (!sp) {
        // Not inside lifted code: a guest stack inside this thread's own stack, so that a scan of
        // the thread's stack (the GC's, from its stack pointer to the top) sees it too: half of
        // what's free below here, at most GUEST_STACK.
        uint8_t *top = pthread_get_stackaddr_np(pthread_self());
        size_t size = pthread_get_stacksize_np(pthread_self());
        uint8_t here;
        size_t free_ = (size_t)(&here - (top - size));
        size_t n = free_ / 2 > GUEST_STACK ? GUEST_STACK : free_ / 2;
        uint8_t *g = __builtin_alloca(n);
        sp = (uint64_t)(uintptr_t)g + n - 4096;   // headroom above the first frame
    }
    sp = (sp - 256) & ~15ull;                // below whatever the interrupted code had (no red zone
                                             // in lifted code, but stay clear anyway)
    if (t->types) {                          // an Objective-C method: by its type encoding
        if (a64_enter_typed(f, r, t->types, sp)) { fprintf(stderr, "[reverse] %s: can't pass %s\n", t->what, t->types); abort(); }
        a64_set_guest_sp(outer);
        return;
    }
    cpu_t c;
    memset(&c, 0, sizeof c);
    for (int k = 0; k < 6; k++) c.gpr[int_regs[k]] = r->x[k];
    for (int k = 0; k < 8; k++) memcpy(c.xmm[k], r->v[k], 16);
    // System V's 7th and 8th integer arguments are on the stack: x6, x7 (and AAPCS64's own
    // stack arguments after them).
    const uint64_t *caller_stack = (const uint64_t *)(uintptr_t)r->nstack;
    sp -= 8 * 8;
    ST64(sp, r->x[6]);
    ST64(sp + 8, r->x[7]);
    for (int k = 0; k < 6; k++) ST64(sp + 16 + 8 * k, caller_stack[k]);
    sp -= 8;
    ST64(sp, 0);                             // the return address
    c.gpr[RSP] = sp;
    f(&c);
    a64_set_guest_sp(outer);
    r->x[0] = c.gpr[RAX];
    r->x[1] = c.gpr[RDX];
    memcpy(r->v[0], c.xmm[0], 16);
    memcpy(r->v[1], c.xmm[1], 16);
}
