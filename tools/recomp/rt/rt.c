// Runtime for lifted code: call dispatch (see recomp.h).
#include "recomp.h"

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
    // call_native pushes its own into the same slot, so the callee sees the same stack.
    c->gpr[RSP] += 8;
    call_native(c, target);
}
