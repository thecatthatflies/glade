// Runtime for lifted code: call dispatch, per-thread side stacks, patching (see recomp.h).
#include <pthread.h>
#include <stdio.h>
#include <sys/mman.h>

#include "recomp.h"

#define SIDE_STACK_SIZE (4u << 20)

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
    t = (rt_thread *)(stack + SIDE_STACK_SIZE - 64);      // the state sits at the top of its stack
    t->side_sp = (uint64_t)(uintptr_t)t & ~15ull;
    t->fn = 0;
    pthread_setspecific(rt_key, t);
    return t;
}

lifted_fn rt_lookup(uint64_t va) {
    unsigned lo = 0, hi = lifted_count;
    while (lo < hi) {
        unsigned mid = (lo + hi) / 2;
        if (lifted_table[mid].va < va) lo = mid + 1;
        else hi = mid;
    }
    return lo < lifted_count && lifted_table[lo].va == va ? lifted_table[lo].fn : 0;
}

void rt_call(cpu_t *c, uint64_t target) {
    lifted_fn f = rt_lookup(target);
    if (f) { f(c); return; }
    // Original code: drop the return address the lifted caller pushed; the real `call` in
    // call_native pushes its own into the same slot, so the callee sees the same stack. Put the
    // old value back afterwards: for a tail call it is our own caller's return address, which
    // rt_entry returns through.
    uint64_t ra = LD64(c->gpr[RSP]);
    c->gpr[RSP] += 8;
    rt_thread_init();
    call_native(c, target);
    ST64(c->gpr[RSP] - 8, ra);
}

// Sends calls to the original function at va to the lifted one: `mov r10, f; mov r11, rt_entry;
// jmp r11` over its first 23 bytes. The lifter only offers functions where that is safe (long
// enough, nothing jumps into those bytes).
extern void rt_entry(void);
int rt_patch(uint64_t va, lifted_fn f) {
    uint8_t stub[RT_PATCH_SIZE] = {0x49, 0xba, 0, 0, 0, 0, 0, 0, 0, 0, 0x49, 0xbb, 0, 0, 0, 0, 0, 0, 0, 0, 0x41, 0xff, 0xe3};
    uint64_t fn = (uint64_t)(uintptr_t)f, entry = (uint64_t)(uintptr_t)rt_entry;
    memcpy(stub + 2, &fn, 8);
    memcpy(stub + 12, &entry, 8);
    uintptr_t page = va & ~0xfffull, end = (va + RT_PATCH_SIZE + 0xfff) & ~0xfffull;
    if (mprotect((void *)page, end - page, PROT_READ | PROT_WRITE | PROT_EXEC)) return -1;
    memcpy((void *)(uintptr_t)va, stub, sizeof stub);
    mprotect((void *)page, end - page, PROT_READ | PROT_EXEC);
    return 0;
}
