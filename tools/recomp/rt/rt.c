// Runtime for lifted code: call dispatch, per-thread side stacks, patching (see recomp.h).
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <mach/mach.h>
#include <sys/mman.h>

#include "recomp.h"

int rt_ssse3_cpu;
__attribute__((constructor)) static void rt_cpu_from_env(void) { rt_ssse3_cpu = getenv("GLADE_SSSE3_CPU") != NULL; }

#define SIDE_STACK_SIZE (4u << 20)

#include <stddef.h>
// call_native_x86.S uses these offsets.
_Static_assert(offsetof(rt_thread, side_sp) == 0 && offsetof(rt_thread, fn) == 8 && offsetof(rt_thread, native_slot) == 16 &&
               offsetof(rt_thread, nshadow) == 24 && offsetof(rt_thread, scratch) == 32 && offsetof(rt_thread, shadow) == 40,
               "rt_thread layout");
_Static_assert(sizeof(rt_shadow) == 32 && offsetof(rt_shadow, slot) == 0 && offsetof(rt_shadow, host) == 24, "rt_shadow layout");

uint64_t rt_tls_off;                         // gs offset of the thread state slot (key * 8)
static pthread_key_t rt_key;

__attribute__((constructor)) static void rt_init_key(void) {
    pthread_key_create(&rt_key, NULL);
    rt_tls_off = (uint64_t)rt_key * 8;
}

rt_thread *rt_thread_init(void) {
    rt_thread *t = pthread_getspecific(rt_key);
    if (t) return t;
    uint8_t *stack = mmap(NULL, SIDE_STACK_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    t = (rt_thread *)(stack + SIDE_STACK_SIZE - ((sizeof(rt_thread) + 63) & ~63ul));   // state on top
    t->side_sp = (uint64_t)(uintptr_t)t & ~15ull;
    t->fn = 0;
    t->native_slot = ~0ull;
    t->nshadow = 0;
    pthread_setspecific(rt_key, t);
    return t;
}

// x86: gs's base isn't readable directly. TSD slot 0 holds pthread_self() and the array sits
// inside the pthread structure, so the base is the first word of that structure equal to it,
// checked against a few slots read through gs.
uint64_t rt_gs_base(void) {
    rt_thread *t = pthread_getspecific(rt_key);   // cached in the thread's state (no __thread:
    if (t && t->gs_base) return t->gs_base;       // its lazy allocation can deadlock under the GC)
    uint64_t self = (uint64_t)(uintptr_t)pthread_self();
    for (uint64_t *p = (uint64_t *)(uintptr_t)self; p < (uint64_t *)(uintptr_t)(self + 4096); p++) {
        if (*p != self) continue;
        int ok = 1;
        for (unsigned k = 1; k < 8 && ok; k++) {
            uint64_t v;
            __asm__ volatile("movq %%gs:(%1), %0" : "=r"(v) : "r"((uint64_t)k * 8));
            ok = p[k] == v;
        }
        if (ok) { if (t) t->gs_base = (uint64_t)(uintptr_t)p; return (uint64_t)(uintptr_t)p; }
    }
    __builtin_trap();
}

// rt_entry's slow path: first lifted code on this thread, or an exception has unwound past calls
// into original code that lifted code made (their frames, and the lifted frames that made them,
// are gone; give their side stack back).
void rt_thread_enter(uint64_t guest_rsp) {
    rt_thread *t = rt_thread_init();
    // Strictly above: entering at exactly a call's slot is original code tail-jumping to lifted
    // code from inside that call (its return address is still in the slot).
    while (t->nshadow && t->shadow[t->nshadow - 1].slot < guest_rsp) {
        t->side_sp = t->shadow[t->nshadow - 1].side_sp;
        t->nshadow--;
    }
    t->native_slot = t->nshadow ? t->shadow[t->nshadow - 1].slot : ~0ull;
}

extern char call_native_ret[];
uint64_t rt_return_fixup(uint64_t rip, uint64_t rsp) {
    if (rip != (uint64_t)(uintptr_t)call_native_ret) return 0;
    rt_thread *t = pthread_getspecific(rt_key);
    if (!t) return 0;
    for (uint64_t i = t->nshadow; i-- > 0;)
        if (t->shadow[i].slot == rsp - 8) return t->shadow[i].ra;
    return 0;
}

// When set (one byte per lifted_table entry), only the enabled lifted functions are used: the
// patch mod sets it when told to run a subset, so that "these functions run lifted" also holds for
// calls between lifted functions, not just for entries from original code.
const unsigned char *rt_enabled;
const unsigned char *rt_direct_en;
const uint64_t *rt_teb_key_ptr;

// The images with lifted code: GameAssembly (set first, by rt_set_table) and any image dyld
// slides, whose table is keyed by its unslid addresses (rt_add_image).
typedef struct { uint64_t slide, lo, hi; const lifted_entry *table; unsigned count; const unsigned char *enabled; } rt_image;
static rt_image images[4];
static unsigned nimages;

static void set_image(unsigned k, uint64_t slide, const lifted_entry *t, unsigned count, const unsigned char *enabled) {
    images[k] = (rt_image){slide, count ? t[0].va : 1, count ? t[count - 1].va : 0, t, count, enabled};
}
void rt_set_table(const lifted_entry *t, unsigned count) {
    set_image(0, 0, t, count, NULL);
    if (!nimages) nimages = 1;
}
int rt_add_image(uint64_t slide, const lifted_entry *t, unsigned count, const unsigned char *enabled) {
    if (nimages == 0) nimages = 1;           // slot 0 stays GameAssembly's
    if (nimages == sizeof images / sizeof *images) return -1;
    set_image(nimages++, slide, t, count, enabled);
    return 0;
}

static long find(const rt_image *im, uint64_t va) {
    unsigned lo = 0, hi = im->count;
    while (lo < hi) {
        unsigned mid = (lo + hi) / 2;
        if (im->table[mid].va < va) lo = mid + 1;
        else hi = mid;
    }
    return lo < im->count && im->table[lo].va == va ? (long)lo : -1;
}

// Index into GameAssembly's table (the patch mod's subsets and rt_enabled are about it).
long rt_index(uint64_t va) { return find(&images[0], va); }

static lifted_fn lookup_slow(uint64_t va) {
    for (unsigned k = 0; k < nimages; k++) {
        const rt_image *im = &images[k];
        uint64_t v = va - im->slide;
        if (v < im->lo || v > im->hi) continue;
        long i = find(im, v);
        if (i < 0) return 0;
        const unsigned char *en = k ? im->enabled : rt_enabled;
        return !en || en[i] ? im->table[i].fn : 0;
    }
    return 0;
}

// Every call out of lifted code asks this, so the answers are cached per thread: direct-mapped,
// in the thread's state (zeroed memory; no locking; the tables and enabled bitmaps never change
// once code runs), fn 0 meaning original code. A thread without state yet takes the slow path.
lifted_fn rt_lookup(uint64_t va) {
    rt_thread *t = pthread_getspecific(rt_key);
    if (!t) return lookup_slow(va);
    unsigned h = (unsigned)((va ^ (va >> 12)) & (RT_LOOKUP_CACHE - 1));
    if (t->lookup_cache[h].va == va) return t->lookup_cache[h].fn;
    lifted_fn f = lookup_slow(va);
    t->lookup_cache[h].fn = f;
    t->lookup_cache[h].va = va;
    return f;
}

void rt_call_site(cpu_t *c, uint64_t target, uint64_t slide, const lifted_entry **site) {
    (void)slide, (void)site;                 // (x86: no caching; the lookup is cheap next to a crossing)
    rt_call(c, target);
}

void rt_call(cpu_t *c, uint64_t target) {
    lifted_fn f = rt_lookup(target);
    // Read once: getenv takes libc's environment lock, and the garbage collector suspends threads
    // wherever they are; a thread suspended inside getenv would block every other caller here.
    static int trace = -1, check = -1;
    if (trace < 0) trace = getenv("GLADE_RT_TRACE") ? atoi(getenv("GLADE_RT_TRACE")) : 0;
    if (check < 0) check = getenv("GLADE_RT_CHECK") != NULL;
    if (trace > 0) {                         // debugging: the first GLADE_RT_TRACE calls out of lifted code
        trace--;
        fprintf(stderr, "[rt] call %#llx (%s), return address %#llx, rsp %#llx, rcx %#llx, r11 %#llx\n", (unsigned long long)target,
                f ? "lifted" : "original", (unsigned long long)LD64(c->gpr[RSP]), (unsigned long long)c->gpr[RSP],
                (unsigned long long)c->gpr[RCX], (unsigned long long)c->gpr[R11]);
    }
    if (f) { f(c); return; }
    // Original code: drop the return address the lifted caller pushed; the real `call` in
    // call_native pushes its own into the same slot, so the callee sees the same stack. Put the
    // old value back afterwards: for a tail call it is our own caller's return address, which
    // rt_entry returns through.
    uint64_t ra = LD64(c->gpr[RSP]);
    rt_thread *t = rt_thread_init();
    if (t->nshadow == RT_SHADOW_MAX) __builtin_trap();
    rt_shadow *sh = &t->shadow[t->nshadow++];
    sh->slot = c->gpr[RSP];
    sh->ra = ra;
    sh->side_sp = t->side_sp;
    sh->host = 0;                            // call_native fills it in
    uint64_t outer = t->native_slot;
    t->native_slot = sh->slot;
    c->gpr[RSP] += 8;
    uint64_t want_rsp = c->gpr[RSP];
    call_native(c, target);
    if (check && c->gpr[RSP] != want_rsp)   // debugging: a native call that moved rsp
        fprintf(stderr, "[rt] native call to %#llx returned with rsp %+lld (return address %#llx)\n",
                (unsigned long long)target, (long long)(c->gpr[RSP] - want_rsp), (unsigned long long)ra);
    ST64(c->gpr[RSP] - 8, ra);
    t->nshadow--;
    t->native_slot = outer;
}

// Sends calls to the original function at va to the lifted one: `jmp [rip]` + the address of a
// trampoline over its first 14 bytes; the trampoline (28 bytes, in memory of our own) pushes the
// lifted function and jumps to rt_entry. No register is touched on the way. The lifter only
// offers functions where that is safe (long enough, nothing jumps into those bytes).
extern void rt_entry(void);
int rt_patch(uint64_t va, lifted_fn f) {
    static uint8_t *tramps, *next, *end;
    if (next == end) {
        size_t size = 1u << 22;
        tramps = mmap(NULL, size, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (tramps == MAP_FAILED) return -1;
        next = tramps;
        end = tramps + size / 28 * 28;
    }
    uint8_t *t = next;
    next += 28;
    static const uint8_t code[12] = {0xff, 0x35, 6, 0, 0, 0, 0xff, 0x25, 8, 0, 0, 0};   // push [fn]; jmp [rt_entry]
    uint64_t fn = (uint64_t)(uintptr_t)f, entry = (uint64_t)(uintptr_t)rt_entry, tramp = (uint64_t)(uintptr_t)t;
    memcpy(t, code, 12);
    memcpy(t + 12, &fn, 8);
    memcpy(t + 20, &entry, 8);
    uint8_t stub[RT_PATCH_SIZE] = {0xff, 0x25, 0, 0, 0, 0};                              // jmp [rip + 0]
    memcpy(stub + 6, &tramp, 8);
    uintptr_t page = va & ~0xfffull, pend = (va + RT_PATCH_SIZE + 0xfff) & ~0xfffull;
    if (mprotect((void *)page, pend - page, PROT_READ | PROT_WRITE | PROT_EXEC)) {
        // An image dyld mapped: its code pages can't become writable, but the process can get its
        // own copy of them (VM_PROT_COPY), patch that, and make it executable again.
        if (vm_protect(mach_task_self(), page, pend - page, FALSE, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY)) return -1;
        memcpy((void *)(uintptr_t)va, stub, sizeof stub);
        return vm_protect(mach_task_self(), page, pend - page, FALSE, VM_PROT_READ | VM_PROT_EXECUTE) ? -1 : 0;
    }
    memcpy((void *)(uintptr_t)va, stub, sizeof stub);
    mprotect((void *)page, pend - page, PROT_READ | PROT_EXEC);
    return 0;
}
