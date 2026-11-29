// The recompiled-code runtime for lifted code built for arm64 (roadmap step 5, stage 4). Lifted
// code runs natively here, so there is no crossing into original x86 code: a call to an address
// with no lifted function goes to rt_native_call, which a host sets (an import thunk, a test
// harness), else it is fatal. Same image tables and lookup as rt.c.
#include <stdio.h>
#include <stdlib.h>

#include "recomp.h"

const unsigned char *rt_enabled;
const unsigned char *rt_direct_en;
const uint64_t *rt_teb_key_ptr;
void (*rt_native_call)(cpu_t *c, uint64_t target);

typedef struct { uint64_t slide, lo, hi; const lifted_entry *table; unsigned count; const unsigned char *enabled; } rt_image;
static rt_image images[8];
static unsigned nimages;

int rt_add_image(uint64_t slide, const lifted_entry *t, unsigned count, const unsigned char *enabled) {
    if (nimages == sizeof images / sizeof *images) return -1;
    images[nimages++] = (rt_image){slide, count ? t[0].va : 1, count ? t[count - 1].va : 0, t, count, enabled};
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

lifted_fn rt_lookup(uint64_t va) {
    for (unsigned k = 0; k < nimages; k++) {
        const rt_image *im = &images[k];
        uint64_t v = va - im->slide;
        if (v < im->lo || v > im->hi) continue;
        long i = find(im, v);
        if (i < 0) continue;                 // another table for the same image may have it
        return !im->enabled || im->enabled[i] ? im->table[i].fn : 0;
    }
    return 0;
}

void rt_call(cpu_t *c, uint64_t target) {
    lifted_fn f = rt_lookup(target);
    if (f) { f(c); return; }
    if (rt_native_call) { rt_native_call(c, target); return; }
    fprintf(stderr, "[rt] call to %#llx: no lifted code there, and no way to run x86 code\n", (unsigned long long)target);
    abort();
}
